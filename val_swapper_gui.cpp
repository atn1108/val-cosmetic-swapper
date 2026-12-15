#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr UINT WM_SCAN_DONE       = WM_APP + 1;
constexpr UINT WM_LOG_LINE        = WM_APP + 2;

constexpr int IDC_EDIT_PAKS       = 101;
constexpr int IDC_BTN_BROWSE      = 102;
constexpr int IDC_EDIT_AES        = 103;
constexpr int IDC_BTN_SCAN        = 104;
constexpr int IDC_RADIO_DIRECT    = 105;
constexpr int IDC_RADIO_SHADOW    = 106;
constexpr int IDC_LIST_WEAPONS    = 107;
constexpr int IDC_LIST_SKINS      = 108;
constexpr int IDC_EDIT_SRC_ID     = 109;
constexpr int IDC_EDIT_DST_ID     = 110;
constexpr int IDC_BTN_ADD_MOD     = 111;
constexpr int IDC_BTN_REMOVE_MOD  = 112;
constexpr int IDC_LIST_QUEUE      = 113;
constexpr int IDC_BTN_APPLY       = 114;
constexpr int IDC_BTN_RESTORE     = 115;
constexpr int IDC_EDIT_LOG        = 116;

// AES Key mac dinh cua Valorant UE4/UE5 IoStore
constexpr wchar_t DEFAULT_VAL_AES_KEY[] = L"0x4BE71AF2459CF83899EC9DC2CB60E22AC4B3047E0211034BBABE9D174C069DD6";

struct SkinOption {
    std::wstring displayName;
    std::wstring folderKeyword;
    std::wstring utocFile;
    size_t assetCount = 0;
};

struct WeaponEntry {
    std::wstring name;
    std::wstring basePathPrefix;   // vd: Guns/Rifles/AK/
    std::wstring defaultSubfolder; // vd: Base
    std::vector<SkinOption> skins;
};

struct QueuedMod {
    std::wstring weaponName;
    std::wstring skinName;
    std::wstring sourceKeyword;
    std::wstring targetKeyword;
    std::wstring targetUtoc;
    uint64_t manualSrcId = 0;
    uint64_t manualDstId = 0;
};

struct ScannedAsset {
    std::wstring utocPath;
    std::string path;
    std::string fileName;
    uint32_t tocIndex = 0;
    uint64_t chunkId = 0;
    uint8_t chunkType = 0;
};

struct UtocHeaderInfo {
    uint8_t version = 0;
    uint32_t headerSize = 0;
    uint32_t entryCount = 0;
    uint32_t compBlockCount = 0;
    uint32_t compBlockSize = 0;
    uint32_t compMethodCount = 0;
    uint32_t compMethodLen = 0;
    uint32_t dirIndexSize = 0;
    uint8_t containerFlags = 0;
    uint32_t perfectHashSeedsCount = 0;
    uint32_t withoutPerfectHashCount = 0;

    uint64_t chunkIdsOffset = 0;
    uint64_t offsetLengthsOffset = 0;
    uint64_t dirIndexOffset = 0;
    uint64_t chunkMetasOffset = 0;
};

HWND g_hwndMain = nullptr;
HWND g_hEditPaks = nullptr;
HWND g_hEditAes = nullptr;
HWND g_hRadioDirect = nullptr;
HWND g_hRadioShadow = nullptr;
HWND g_hListWeapons = nullptr;
HWND g_hListSkins = nullptr;
HWND g_hEditSrcId = nullptr;
HWND g_hEditDstId = nullptr;
HWND g_hListQueue = nullptr;
HWND g_hEditLog = nullptr;
HFONT g_hFont = nullptr;

std::mutex g_dataMutex;
std::vector<WeaponEntry> g_weapons;
std::vector<QueuedMod> g_queue;
std::vector<ScannedAsset> g_scannedAssets;
bool g_isScanning = false;

void AppendLogUI(const std::wstring& msg) {
    if (!g_hEditLog) return;
    int len = GetWindowTextLengthW(g_hEditLog);
    SendMessageW(g_hEditLog, EM_SETSEL, len, len);
    std::wstring line = msg + L"\r\n";
    SendMessageW(g_hEditLog, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
}

void PostLog(const std::wstring& msg) {
    if (!g_hwndMain) return;
    auto* copy = new std::wstring(msg);
    PostMessageW(g_hwndMain, WM_LOG_LINE, 0, reinterpret_cast<LPARAM>(copy));
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int sz = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(sz, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), sz, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int sz = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(sz, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), sz);
    return out;
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::wstring GetControlText(HWND h) {
    int len = GetWindowTextLengthW(h);
    std::wstring buf(len + 1, L'\0');
    GetWindowTextW(h, buf.data(), len + 1);
    buf.resize(len);
    return buf;
}

uint64_t ParseHexOrDec64(const std::wstring& s) {
    std::wstring t = s;
    t.erase(std::remove_if(t.begin(), t.end(), iswspace), t.end());
    if (t.empty()) return 0;
    try {
        if (t.size() > 2 && (t.rfind(L"0x", 0) == 0 || t.rfind(L"0X", 0) == 0)) {
            return std::stoull(t.substr(2), nullptr, 16);
        }
        return std::stoull(t, nullptr, 16);
    } catch (...) {
        return 0;
    }
}

bool ParseHexKey32(const std::wstring& hexW, std::vector<uint8_t>& keyOut) {
    std::string h = WideToUtf8(hexW);
    h.erase(std::remove_if(h.begin(), h.end(), [](unsigned char c) { return std::isspace(c); }), h.end());
    if (h.size() >= 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) {
        h = h.substr(2);
    }
    if (h.size() != 64) return false;
    keyOut.resize(32);
    for (size_t i = 0; i < 32; ++i) {
        keyOut[i] = static_cast<uint8_t>(std::stoul(h.substr(i * 2, 2), nullptr, 16));
    }
    return true;
}

std::wstring AutoDetectAesKey() {
    // 1. Thu doc tu FModel Settings.json neu may da cai FModel
    wchar_t appData[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData))) {
        fs::path fmodelCfg = fs::path(appData) / L"FModel" / L"AppSettings.json";
        if (fs::exists(fmodelCfg)) {
            std::ifstream ifs{fmodelCfg};
            std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            auto pos = content.find("MainKey");
            if (pos != std::string::npos) {
                auto q1 = content.find("0x", pos);
                if (q1 != std::string::npos && q1 + 66 <= content.size()) {
                    return Utf8ToWide(content.substr(q1, 66));
                }
            }
        }
    }
    // 2. Fallback dung AES Key mac dinh cua Valorant
    return DEFAULT_VAL_AES_KEY;
}

std::wstring AutoDetectPaksDir() {
    std::wstring yaml = L"C:\\ProgramData\\Riot Games\\Metadata\\valorant.live\\valorant.live.product_settings.yaml";
    std::ifstream ifs{fs::path(yaml)};
    if (ifs.is_open()) {
        std::string line;
        while (std::getline(ifs, line)) {
            auto pos = line.find("product_install_full_path:");
            if (pos != std::string::npos) {
                std::string val = line.substr(pos + 26);
                val.erase(std::remove(val.begin(), val.end(), '\"'), val.end());
                val.erase(std::remove(val.begin(), val.end(), '\r'), val.end());
                auto first = val.find_first_not_of(" \t");
                if (first != std::string::npos) val = val.substr(first);
                fs::path p = fs::path(Utf8ToWide(val)) / L"ShooterGame" / L"Content" / L"Paks";
                if (fs::exists(p)) return p.make_preferred().wstring();
            }
        }
    }
    for (wchar_t drv : {L'C', L'D', L'E', L'F', L'G'}) {
        std::wstring cand = std::wstring(1, drv) + L":\\Riot Games\\VALORANT\\live\\ShooterGame\\Content\\Paks";
        if (fs::exists(cand)) return cand;
    }
    return L"";
}

void InitDefaultWeapons() {
    g_weapons = {
        { L"Vandal",        L"/AK/",           L"Base", {} },
        { L"Phantom",       L"/Carbine/",      L"Base", {} },
        { L"Operator",      L"/Boltsniper/",   L"Base", {} },
        { L"Sheriff",       L"/Revolver/",     L"Base", {} },
        { L"Ghost",         L"/Luger/",        L"Base", {} },
        { L"Classic",       L"/BasePistol/",   L"Base", {} },
        { L"Spectre",       L"/MP5/",          L"Base", {} },
        { L"Guardian",      L"/DMR/",          L"Base", {} },
        { L"Bulldog",       L"/Burst/",        L"Base", {} },
        { L"Marshal",       L"/LeverSniper/",  L"Base", {} },
        { L"Outlaw",        L"/DoubleSniper/", L"Base", {} },
        { L"Melee / Knife", L"/Melee/",        L"Base", {} }
    };
}

bool ParseUtocHeaderFromBytes(const std::vector<uint8_t>& buf, UtocHeaderInfo& out) {
    if (buf.size() < 144) return false;
    if (std::memcmp(buf.data(), "-==--==--==--==-", 16) != 0) return false;

    auto r32 = [&](size_t o) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, buf.data() + o, 4);
        return v;
    };

    out.version = buf[0x10];
    out.headerSize = r32(0x14);
    out.entryCount = r32(0x18);
    out.compBlockCount = r32(0x1C);
    out.compBlockSize = r32(0x20);
    out.compMethodCount = r32(0x24);
    out.compMethodLen = r32(0x28);
    out.dirIndexSize = r32(0x30);
    out.containerFlags = buf[0x50];
    out.perfectHashSeedsCount = r32(0x54);
    out.withoutPerfectHashCount = r32(0x60);

    uint64_t off = out.headerSize;
    out.chunkIdsOffset = off;
    off += static_cast<uint64_t>(out.entryCount) * 12;
    out.offsetLengthsOffset = off;
    off += static_cast<uint64_t>(out.entryCount) * 10;
    if (out.version >= 3) {
        off += static_cast<uint64_t>(out.perfectHashSeedsCount) * 4;
        off += static_cast<uint64_t>(out.withoutPerfectHashCount) * 4;
    }
    off += static_cast<uint64_t>(out.compBlockCount) * out.compBlockSize;
    off += static_cast<uint64_t>(out.compMethodCount) * out.compMethodLen;

    // Neu container co co Signed (EIoContainerFlags::Signed = 1 << 2 = 0x04)
    // thi sau CompressionMethods la HashSize (int32) + TocSignature + BlockSignature + ChunkBlockSignatures[CompBlockCount * 20]
    if ((out.containerFlags & 0x04) != 0 && off + 4 <= buf.size()) {
        int32_t hashSize = 0;
        std::memcpy(&hashSize, buf.data() + off, 4);
        off += 4;
        if (hashSize > 0 && hashSize <= 4096) {
            off += static_cast<uint64_t>(hashSize) * 2;
        }
        off += static_cast<uint64_t>(out.compBlockCount) * 20;
    }

    out.dirIndexOffset = off;
    off += out.dirIndexSize;
    out.chunkMetasOffset = off;
    return true;
}

bool DecryptAesEcb(const std::vector<uint8_t>& key, std::vector<uint8_t>& data) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
    if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
                          sizeof(BCRYPT_CHAIN_MODE_ECB), 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }
    if (BCryptGenerateSymmetricKey(hAlg, &hKey, nullptr, 0, const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }
    ULONG cbResult = 0;
    NTSTATUS st = BCryptDecrypt(hKey, data.data(), static_cast<ULONG>(data.size()), nullptr, nullptr, 0,
                                data.data(), static_cast<ULONG>(data.size()), &cbResult, 0);
    BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return st == 0;
}

bool ScanSingleUtoc(const std::wstring& utocPath, const std::vector<uint8_t>& aesKey, std::vector<ScannedAsset>& outAssets) {
    std::ifstream ifs{fs::path(utocPath), std::ios::binary | std::ios::ate};
    if (!ifs.is_open()) return false;
    size_t fileSize = static_cast<size_t>(ifs.tellg());
    if (fileSize < 144) return false;
    ifs.seekg(0);
    std::vector<uint8_t> buf(fileSize);
    ifs.read(reinterpret_cast<char*>(buf.data()), fileSize);

    UtocHeaderInfo hdr{};
    if (!ParseUtocHeaderFromBytes(buf, hdr)) return false;
    if (hdr.dirIndexSize == 0 || hdr.dirIndexOffset + hdr.dirIndexSize > buf.size()) return false;

    std::vector<uint8_t> dirBytes(buf.begin() + hdr.dirIndexOffset, buf.begin() + hdr.dirIndexOffset + hdr.dirIndexSize);
    if ((hdr.containerFlags & 2) != 0) {
        if (aesKey.size() != 32 || !DecryptAesEcb(aesKey, dirBytes)) return false;
    }

    size_t cur = 0;
    auto readI32 = [&]() -> int32_t {
        if (cur + 4 > dirBytes.size()) return 0;
        int32_t v = 0;
        std::memcpy(&v, dirBytes.data() + cur, 4);
        cur += 4;
        return v;
    };
    auto readU32 = [&]() -> uint32_t {
        if (cur + 4 > dirBytes.size()) return 0;
        uint32_t v = 0;
        std::memcpy(&v, dirBytes.data() + cur, 4);
        cur += 4;
        return v;
    };
    auto readFString = [&]() -> std::string {
        int32_t len = readI32();
        if (len == 0) return {};
        if (len > 0) {
            if (cur + len > dirBytes.size()) return {};
            std::string s(reinterpret_cast<const char*>(dirBytes.data() + cur), len > 1 ? len - 1 : 0);
            cur += len;
            return s;
        } else {
            size_t bytes = static_cast<size_t>(-len) * 2;
            if (cur + bytes > dirBytes.size()) return {};
            std::wstring w(reinterpret_cast<const wchar_t*>(dirBytes.data() + cur), (-len) > 1 ? (-len - 1) : 0);
            cur += bytes;
            return WideToUtf8(w);
        }
    };

    std::string mountPoint = readFString();
    int32_t dirCount = readI32();
    if (dirCount <= 0 || dirCount > 500000) return false;

    struct DirNode { uint32_t nameIdx, firstChild, nextSibling, firstFile; };
    struct FileNode { uint32_t nameIdx, nextFile, userData; };

    std::vector<DirNode> dirs(dirCount);
    for (int32_t i = 0; i < dirCount; ++i) {
        dirs[i] = { readU32(), readU32(), readU32(), readU32() };
    }
    int32_t fileCount = readI32();
    if (fileCount < 0 || fileCount > 2000000) return false;
    std::vector<FileNode> files(fileCount);
    for (int32_t i = 0; i < fileCount; ++i) {
        files[i] = { readU32(), readU32(), readU32() };
    }
    int32_t strCount = readI32();
    if (strCount < 0 || strCount > 2000000) return false;
    std::vector<std::string> strings(strCount);
    for (int32_t i = 0; i < strCount; ++i) {
        strings[i] = readFString();
    }

    constexpr uint32_t NONE_IDX = 0xFFFFFFFFu;
    struct StackItem { uint32_t idx; std::string path; };
    std::vector<StackItem> stack;
    while (!mountPoint.empty() && mountPoint.back() == '/') mountPoint.pop_back();
    stack.push_back({ 0, mountPoint });

    while (!stack.empty()) {
        auto top = stack.back();
        stack.pop_back();
        const auto& d = dirs[top.idx];
        std::string curPath = top.path;
        if (top.idx != 0 && d.nameIdx != NONE_IDX && d.nameIdx < static_cast<uint32_t>(strCount)) {
            curPath += "/" + strings[d.nameIdx];
        }

        uint32_t fIdx = d.firstFile;
        while (fIdx != NONE_IDX && fIdx < static_cast<uint32_t>(fileCount)) {
            const auto& f = files[fIdx];
            std::string fname = (f.nameIdx < static_cast<uint32_t>(strCount)) ? strings[f.nameIdx] : "unknown";
            uint32_t tocIdx = f.userData;
            if (tocIdx < hdr.entryCount) {
                uint64_t cid = 0;
                std::memcpy(&cid, buf.data() + hdr.chunkIdsOffset + static_cast<size_t>(tocIdx) * 12, 8);
                uint8_t ctype = buf[hdr.chunkIdsOffset + static_cast<size_t>(tocIdx) * 12 + 11];
                outAssets.push_back({ utocPath, curPath + "/" + fname, fname, tocIdx, cid, ctype });
            }
            fIdx = f.nextFile;
        }

        if (d.nextSibling != NONE_IDX && d.nextSibling < static_cast<uint32_t>(dirCount)) {
            stack.push_back({ d.nextSibling, top.path });
        }
        if (d.firstChild != NONE_IDX && d.firstChild < static_cast<uint32_t>(dirCount)) {
            stack.push_back({ d.firstChild, curPath });
        }
    }
    return true;
}

bool ScanSinglePak(const std::wstring& pakPath, const std::vector<uint8_t>& aesKey, std::vector<ScannedAsset>& outAssets) {
    std::ifstream ifs{fs::path(pakPath), std::ios::binary | std::ios::ate};
    if (!ifs.is_open()) return false;
    int64_t fileSize = static_cast<int64_t>(ifs.tellg());
    if (fileSize < 64) return false;

    int64_t tailSize = std::min<int64_t>(fileSize, 512);
    ifs.seekg(fileSize - tailSize);
    std::vector<uint8_t> tail(static_cast<size_t>(tailSize));
    ifs.read(reinterpret_cast<char*>(tail.data()), tailSize);

    // Tim FPakInfo magic 0x5A6F12E1 tu cuoi file
    int magicPos = -1;
    for (int i = static_cast<int>(tail.size()) - 44; i >= 17; --i) {
        uint32_t m = 0;
        std::memcpy(&m, tail.data() + i, 4);
        if (m == 0x5A6F12E1u) {
            magicPos = i;
            break;
        }
    }
    if (magicPos < 17) return false;

    uint8_t bEncrypted = tail[magicPos - 1];
    int32_t version = 0;
    int64_t indexOffset = 0;
    int64_t indexSize = 0;
    std::memcpy(&version, tail.data() + magicPos + 4, 4);
    std::memcpy(&indexOffset, tail.data() + magicPos + 8, 8);
    std::memcpy(&indexSize, tail.data() + magicPos + 16, 8);

    if (indexOffset <= 0 || indexSize <= 0 || indexOffset + indexSize > fileSize) return false;

    std::vector<uint8_t> idxBuf(static_cast<size_t>(indexSize));
    ifs.seekg(indexOffset);
    ifs.read(reinterpret_cast<char*>(idxBuf.data()), indexSize);

    if (bEncrypted) {
        if (aesKey.size() != 32 || (idxBuf.size() % 16) != 0 || !DecryptAesEcb(aesKey, idxBuf)) {
            return false;
        }
    }

    auto makeReader = [](const std::vector<uint8_t>& b) {
        struct R {
            const std::vector<uint8_t>& buf;
            size_t cur = 0;
            int32_t i32() {
                if (cur + 4 > buf.size()) return 0;
                int32_t v = 0; std::memcpy(&v, buf.data() + cur, 4); cur += 4; return v;
            }
            int64_t i64() {
                if (cur + 8 > buf.size()) return 0;
                int64_t v = 0; std::memcpy(&v, buf.data() + cur, 8); cur += 8; return v;
            }
            uint64_t u64() {
                if (cur + 8 > buf.size()) return 0;
                uint64_t v = 0; std::memcpy(&v, buf.data() + cur, 8); cur += 8; return v;
            }
            std::string fstr() {
                int32_t len = i32();
                if (len == 0) return {};
                if (len > 0) {
                    if (cur + static_cast<size_t>(len) > buf.size()) return {};
                    std::string s(reinterpret_cast<const char*>(buf.data() + cur), len > 1 ? len - 1 : 0);
                    cur += static_cast<size_t>(len);
                    return s;
                } else {
                    size_t bytes = static_cast<size_t>(-len) * 2;
                    if (cur + bytes > buf.size()) return {};
                    std::wstring w(reinterpret_cast<const wchar_t*>(buf.data() + cur), (-len) > 1 ? (-len - 1) : 0);
                    cur += bytes;
                    return WideToUtf8(w);
                }
            }
        };
        return R{ b, 0 };
    };

    auto r = makeReader(idxBuf);
    std::string mountPoint = r.fstr();
    int32_t numEntries = r.i32();
    if (numEntries < 0 || numEntries > 5000000) return false;

    if (version >= 10) {
        (void)r.u64(); // PathHashSeed
        int32_t hasPathHash = r.i32();
        if (hasPathHash != 0) {
            r.cur += 8 + 8 + 20;
        }
        int32_t hasFullDir = r.i32();
        if (hasFullDir == 0) return false;

        int64_t fullDirOff = r.i64();
        int64_t fullDirSize = r.i64();
        if (fullDirOff <= 0 || fullDirSize <= 0 || fullDirOff + fullDirSize > fileSize) return false;

        std::vector<uint8_t> dirBuf(static_cast<size_t>(fullDirSize));
        ifs.seekg(fullDirOff);
        ifs.read(reinterpret_cast<char*>(dirBuf.data()), fullDirSize);
        if (bEncrypted) {
            if ((dirBuf.size() % 16) != 0 || !DecryptAesEcb(aesKey, dirBuf)) return false;
        }

        auto dr = makeReader(dirBuf);
        int32_t dirCount = dr.i32();
        if (dirCount < 0 || dirCount > 500000) return false;

        for (int32_t d = 0; d < dirCount; ++d) {
            std::string dirName = dr.fstr();
            int32_t fCount = dr.i32();
            if (fCount < 0 || fCount > 500000) break;
            for (int32_t f = 0; f < fCount; ++f) {
                std::string fname = dr.fstr();
                int32_t encodedOff = dr.i32();
                std::string fullPath = dirName;
                if (!fullPath.empty() && fullPath.back() != '/') fullPath += "/";
                fullPath += fname;
                outAssets.push_back({ pakPath, fullPath, fname, static_cast<uint32_t>(encodedOff), 0, 1 });
            }
        }
        return true;
    }
    return false;
}

void StartBackgroundScan(std::wstring paksDir, std::wstring aesHex) {
    if (g_isScanning) return;
    g_isScanning = true;

    std::thread([paksDir, aesHex]() {
        PostLog(L"[SCAN] Dang tu dong quet tat ca file .pak va .utoc trong: " + paksDir);
        std::vector<uint8_t> keyBytes;
        ParseHexKey32(aesHex, keyBytes);

        std::vector<ScannedAsset> allAssets;
        std::error_code ec;
        int utocFound = 0, utocOk = 0;
        int pakFound = 0, pakOk = 0;

        for (const auto& ent : fs::directory_iterator(paksDir, ec)) {
            if (!ent.is_regular_file()) continue;
            auto ext = ent.path().extension().wstring();
            if (_wcsicmp(ext.c_str(), L".utoc") == 0) {
                ++utocFound;
                if (ScanSingleUtoc(ent.path().wstring(), keyBytes, allAssets)) ++utocOk;
            } else if (_wcsicmp(ext.c_str(), L".pak") == 0) {
                ++pakFound;
                if (ScanSinglePak(ent.path().wstring(), keyBytes, allAssets)) ++pakOk;
            }
        }

        PostLog(L"[INFO] Tim thay " + std::to_wstring(pakFound) + L" file .pak (doc duoc " + std::to_wstring(pakOk) +
                L") va " + std::to_wstring(utocFound) + L" file .utoc (doc duoc " + std::to_wstring(utocOk) + L").");

        // Tu dong nhom cac skin that dang co san tren may theo tung vu khi
        std::vector<WeaponEntry> updatedWeapons;
        {
            std::lock_guard<std::mutex> lk(g_dataMutex);
            updatedWeapons = g_weapons;
        }

        for (auto& w : updatedWeapons) {
            std::string prefixLower = ToLowerAscii(WideToUtf8(w.basePathPrefix));
            std::string defaultLower = ToLowerAscii(WideToUtf8(w.defaultSubfolder));

            struct SkinAccum {
                std::string folderOrig;
                std::string matchedPrefix;
                std::wstring utocFile;
                size_t count = 0;
            };
            std::map<std::string, SkinAccum> foundSkins;

            for (const auto& a : allAssets) {
                std::string pLower = ToLowerAscii(a.path);
                auto pos = pLower.find(prefixLower);
                if (pos == std::string::npos) continue;

                size_t subStart = pos + prefixLower.size();
                auto slashPos = a.path.find('/', subStart);
                if (slashPos == std::string::npos) continue;

                std::string subFolder = a.path.substr(subStart, slashPos - subStart);
                std::string subLower = ToLowerAscii(subFolder);
                size_t endPos = slashPos;
                if (subLower == "themes" || subLower == "skins") {
                    size_t nextStart = slashPos + 1;
                    auto nextSlash = a.path.find('/', nextStart);
                    if (nextSlash != std::string::npos) {
                        subFolder = a.path.substr(nextStart, nextSlash - nextStart);
                        subLower = ToLowerAscii(subFolder);
                        endPos = nextSlash;
                    }
                }
                if (subFolder.empty() || subLower == defaultLower || subLower == "standard" ||
                    subLower == "shared" || subLower == "common" || subLower == "audio" || subLower == "vfx") continue;

                auto& acc = foundSkins[subLower];
                if (acc.count == 0) {
                    acc.folderOrig = subFolder;
                    acc.matchedPrefix = a.path.substr(pos, endPos - pos + 1);
                    acc.utocFile = a.utocPath;
                }
                acc.count++;
            }

            if (!foundSkins.empty()) {
                w.skins.clear();
                for (const auto& [k, acc] : foundSkins) {
                    SkinOption opt;
                    opt.folderKeyword = Utf8ToWide(acc.matchedPrefix);
                    opt.displayName = Utf8ToWide(acc.folderOrig) + L" (" + std::to_wstring(acc.count) + L" assets)";
                    opt.utocFile = acc.utocFile;
                    opt.assetCount = acc.count;
                    w.skins.push_back(std::move(opt));
                }
            }
        }

        // In 3 duong dan mau co chu "equippable" hoac "gun" ra log de kiem chung
        int samplePrinted = 0;
        for (const auto& a : allAssets) {
            std::string pl = ToLowerAscii(a.path);
            if (pl.find("equippable") != std::string::npos || pl.find("/guns/") != std::string::npos) {
                PostLog(L"[SAMPLE] " + Utf8ToWide(a.path));
                if (++samplePrinted >= 3) break;
            }
        }

        {
            std::lock_guard<std::mutex> lk(g_dataMutex);
            g_scannedAssets = std::move(allAssets);
            g_weapons = std::move(updatedWeapons);
        }

        PostLog(L"[SCAN] Hoan tat: tong " + std::to_wstring(g_scannedAssets.size()) + L" assets da quet.");
        g_isScanning = false;
        PostMessageW(g_hwndMain, WM_SCAN_DONE, 0, 0);
    }).detach();
}

void RefreshSkinsForSelectedWeapon() {
    SendMessageW(g_hListSkins, LB_RESETCONTENT, 0, 0);
    std::lock_guard<std::mutex> lk(g_dataMutex);
    int sel = static_cast<int>(SendMessageW(g_hListWeapons, LB_GETCURSEL, 0, 0));
    if (sel < 0 || sel >= static_cast<int>(g_weapons.size())) return;
    for (const auto& sk : g_weapons[sel].skins) {
        SendMessageW(g_hListSkins, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(sk.displayName.c_str()));
    }
    if (!g_weapons[sel].skins.empty()) {
        SendMessageW(g_hListSkins, LB_SETCURSEL, 0, 0);
    }
}

void RefreshQueueList() {
    SendMessageW(g_hListQueue, LB_RESETCONTENT, 0, 0);
    for (const auto& q : g_queue) {
        std::wstring text = q.weaponName + L"  -->  " + q.skinName;
        if (q.manualSrcId != 0 && q.manualDstId != 0) {
            wchar_t buf[64]{};
            swprintf_s(buf, L" [0x%llX -> 0x%llX]", q.manualSrcId, q.manualDstId);
            text += buf;
        }
        SendMessageW(g_hListQueue, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    }
}

bool ContainsInsensitive(const std::string& hay, const std::string& needle) {
    if (needle.empty()) return false;
    auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                          [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
    return it != hay.end();
}

std::wstring FindPrimaryUtoc(const std::wstring& paksDir) {
    std::wstring best;
    uintmax_t bestSize = 0;
    std::error_code ec;
    for (const auto& ent : fs::directory_iterator(paksDir, ec)) {
        if (ent.is_regular_file() && ent.path().extension() == L".utoc") {
            auto sz = ent.file_size(ec);
            if (sz > bestSize) {
                bestSize = sz;
                best = ent.path().wstring();
            }
        }
    }
    return best;
}

void ApplyQueuedMods() {
    std::wstring paksDir = GetControlText(g_hEditPaks);
    if (paksDir.empty() || !fs::exists(paksDir)) {
        AppendLogUI(L"[ERR] Thu muc Paks khong ton tai.");
        return;
    }
    if (g_queue.empty()) {
        AppendLogUI(L"[WARN] Danh sach mod dang trong. Hay chon vu khi + skin va bam Them / Dat Skin.");
        return;
    }

    bool shadowMode = (SendMessageW(g_hRadioShadow, BM_GETCHECK, 0, 0) == BST_CHECKED);

    // Thu thap tat ca cac file .utoc co trong thu muc Paks (hoac da quet)
    std::set<std::wstring> candidateUtocs;
    {
        std::lock_guard<std::mutex> lk(g_dataMutex);
        for (const auto& a : g_scannedAssets) {
            if (_wcsicmp(fs::path(a.utocPath).extension().c_str(), L".utoc") == 0) {
                candidateUtocs.insert(a.utocPath);
            }
        }
    }
    if (candidateUtocs.empty()) {
        std::wstring fb = FindPrimaryUtoc(paksDir);
        if (!fb.empty()) candidateUtocs.insert(fb);
    }

    int grandTotal = 0;
    int bestUtocSwaps = 0;
    std::wstring bestUtocName, bestShadowOut;

    for (const auto& utocPath : candidateUtocs) {
        // Kiem tra truoc xem utocPath nay co cap swap nao khong
        struct PendingSwap { uint32_t idxA; uint32_t idxB; std::string nameA; std::string nameB; };
        std::vector<PendingSwap> pendingSwaps;
        std::vector<std::wstring> modLogs;

        {
            std::lock_guard<std::mutex> lk(g_dataMutex);
            for (const auto& q : g_queue) {
                if (q.manualSrcId != 0 && q.manualDstId != 0) {
                    std::vector<uint32_t> sIdx, dIdx;
                    for (const auto& a : g_scannedAssets) {
                        if (a.utocPath != utocPath) continue;
                        if (a.chunkId == q.manualSrcId) sIdx.push_back(a.tocIndex);
                        if (a.chunkId == q.manualDstId) dIdx.push_back(a.tocIndex);
                    }
                    size_t cnt = std::min(sIdx.size(), dIdx.size());
                    for (size_t k = 0; k < cnt; ++k) {
                        pendingSwaps.push_back({ sIdx[k], dIdx[k], "ManualSrc", "ManualDst" });
                    }
                    if (cnt > 0) {
                        modLogs.push_back(L"[MOD] " + fs::path(utocPath).filename().wstring() + L" | " +
                                          q.weaponName + L" -> " + q.skinName + L" (" + std::to_wstring(cnt) + L" chunks)");
                    }
                    continue;
                }

                std::string weaponPrefix = WideToUtf8(q.sourceKeyword);
                std::string dstKw = WideToUtf8(q.targetKeyword);
                std::vector<const ScannedAsset*> srcExact, dstList;

                std::string weaponCode = ToLowerAscii(weaponPrefix);
                weaponCode.erase(std::remove(weaponCode.begin(), weaponCode.end(), '/'), weaponCode.end());

                std::string dstSkinToken;
                {
                    std::string tmp = dstKw;
                    while (!tmp.empty() && tmp.back() == '/') tmp.pop_back();
                    auto sl = tmp.find_last_of('/');
                    dstSkinToken = ToLowerAscii((sl != std::string::npos) ? tmp.substr(sl + 1) : tmp);
                }

                auto isBaseWeaponAsset = [&](const ScannedAsset& a) -> bool {
                    std::string pl = ToLowerAscii(a.path);
                    std::string fl = ToLowerAscii(a.fileName);
                    if (pl.find("/" + weaponCode + "/") == std::string::npos) return false;
                    if (pl.find("/" + weaponCode + "/base/") != std::string::npos ||
                        pl.find("/" + weaponCode + "/standard/") != std::string::npos ||
                        pl.find("/" + weaponCode + "/s0/") != std::string::npos ||
                        pl.find("/" + weaponCode + "/core/") != std::string::npos ||
                        fl.rfind(weaponCode + "_base_", 0) == 0 ||
                        fl.rfind(weaponCode + "_standard_", 0) == 0 ||
                        fl.rfind(weaponCode + "_s0_", 0) == 0 ||
                        fl.rfind("gn_" + weaponCode + "_s0_", 0) == 0 ||
                        fl.rfind("gn_" + weaponCode + "_base_", 0) == 0 ||
                        fl.rfind("gn_" + weaponCode + "_standard_", 0) == 0 ||
                        fl.rfind("fp_" + weaponCode + "_s0_", 0) == 0 ||
                        fl.rfind("tp_" + weaponCode + "_s0_", 0) == 0) {
                        return true;
                    }
                    return false;
                };

                for (const auto& a : g_scannedAssets) {
                    if (a.utocPath != utocPath) continue;
                    if (ContainsInsensitive(a.path, dstKw)) {
                        dstList.push_back(&a);
                    } else if (isBaseWeaponAsset(a)) {
                        srcExact.push_back(&a);
                    }
                }

                if (srcExact.empty() || dstList.empty()) continue;

                auto normalizeName = [&](const std::string& fn, const std::string& tokenToStrip) -> std::string {
                    std::string s = ToLowerAscii(fn);
                    auto eraseAll = [&](const std::string& tok) {
                        if (tok.size() < 2) return;
                        size_t p = 0;
                        while ((p = s.find(tok, p)) != std::string::npos) s.erase(p, tok.size());
                    };
                    eraseAll(tokenToStrip);
                    eraseAll("assaultrifle_");
                    eraseAll("sniperrifle_");
                    eraseAll("submachinegun_");
                    eraseAll("shotgun_");
                    eraseAll("pistol_");
                    eraseAll("heavymachinegun_");
                    eraseAll("lightmachinegun_");
                    eraseAll("standard");
                    eraseAll("default");
                    eraseAll("base");
                    eraseAll("s0");
                    std::string out;
                    for (char c : s) {
                        if (c == '_' && !out.empty() && out.back() == '_') continue;
                        out.push_back(c);
                    }
                    if (!out.empty() && out.front() == '_') out.erase(out.begin());
                    return out;
                };

                auto classifyRole = [](const std::string& fn) -> std::string {
                    std::string s = ToLowerAscii(fn);
                    bool is1p = (s.find("1p") != std::string::npos || s.find("fp_") != std::string::npos || s.find("_fp") != std::string::npos);
                    bool is3p = (s.find("3p") != std::string::npos || s.find("tp_") != std::string::npos || s.find("_tp") != std::string::npos);
                    std::string view = is1p ? "1p_" : (is3p ? "3p_" : "");
                    if (s.find("primaryasset") != std::string::npos && s.find("chroma") == std::string::npos && s.find("lv") == std::string::npos) return "primary_asset";
                    if (s.find("mag") != std::string::npos && (s.find("sk") != std::string::npos || s.find("mesh") != std::string::npos || s.find("sm_") != std::string::npos)) return view + "mag_mesh";
                    if (s.find("skel") != std::string::npos || s.find("sk_") != std::string::npos || s.find("mesh") != std::string::npos) return view + "skel_mesh";
                    if (s.find("mi_") != std::string::npos || s.find("_mi") != std::string::npos || s.find("mat") != std::string::npos) return view + "mat";
                    if (s.find("_df") != std::string::npos || s.find("_d.") != std::string::npos || s.find("diffuse") != std::string::npos || s.find("albedo") != std::string::npos) return view + "tex_d";
                    if (s.find("_nm") != std::string::npos || s.find("_n.") != std::string::npos || s.find("normal") != std::string::npos) return view + "tex_n";
                    if (s.find("_mra") != std::string::npos || s.find("_m.") != std::string::npos || s.find("orm") != std::string::npos) return view + "tex_m";
                    return "";
                };

                std::map<std::string, const ScannedAsset*> dstByNorm;
                for (const auto* da : dstList) {
                    std::string norm = normalizeName(da->fileName, dstSkinToken);
                    if (!norm.empty() && !dstByNorm.count(norm)) dstByNorm[norm] = da;
                }

                int pairs = 0;
                std::set<uint32_t> usedDst;
                for (const auto* sa : srcExact) {
                    const ScannedAsset* matched = nullptr;
                    std::string sNorm = normalizeName(sa->fileName, "");
                    auto it = dstByNorm.find(sNorm);
                    if (it != dstByNorm.end() && !usedDst.count(it->second->tocIndex) && it->second->chunkType == sa->chunkType) {
                        matched = it->second;
                    } else {
                        std::string sRole = classifyRole(sa->fileName);
                        if (!sRole.empty()) {
                            for (const auto* da : dstList) {
                                if (usedDst.count(da->tocIndex) || sa->chunkType != da->chunkType) continue;
                                if (classifyRole(da->fileName) == sRole) {
                                    matched = da;
                                    break;
                                }
                            }
                        }
                    }

                    if (matched) {
                        pendingSwaps.push_back({ sa->tocIndex, matched->tocIndex, sa->fileName, matched->fileName });
                        usedDst.insert(matched->tocIndex);
                        ++pairs;
                    }
                }

                if (pairs > 0) {
                    modLogs.push_back(L"[MOD] " + fs::path(utocPath).filename().wstring() + L" | " +
                                      q.weaponName + L" -> " + q.skinName +
                                      L" (src=" + std::to_wstring(srcExact.size()) +
                                      L", dst=" + std::to_wstring(dstList.size()) +
                                      L", paired=" + std::to_wstring(pairs) + L" chunks)");
                }
            }
        }

        if (pendingSwaps.empty()) continue;

        std::wstring workUtoc = utocPath;
        if (shadowMode) {
            fs::path shadowDir = fs::current_path() / L"shadow_paks";
            fs::create_directories(shadowDir);
            workUtoc = (shadowDir / (fs::path(utocPath).filename().wstring() + L".swapped")).wstring();
            fs::copy_file(utocPath, workUtoc, fs::copy_options::overwrite_existing);
            AppendLogUI(L"[SHADOW] Tao ban shadow: " + workUtoc);
        } else {
            std::wstring bakPath = utocPath + L".bak";
            if (!fs::exists(bakPath)) {
                fs::copy_file(utocPath, bakPath);
                AppendLogUI(L"[BACKUP] Da tao backup: " + bakPath);
            }
        }

        std::fstream fsUtoc{fs::path(workUtoc), std::ios::in | std::ios::out | std::ios::binary};
        if (!fsUtoc.is_open()) {
            AppendLogUI(L"[ERR] Khong mo duoc file de ghi: " + workUtoc + L" (chay Run as Administrator).");
            continue;
        }

        fsUtoc.seekg(0, std::ios::end);
        size_t sz = static_cast<size_t>(fsUtoc.tellg());
        fsUtoc.seekg(0);
        std::vector<uint8_t> buf(sz);
        fsUtoc.read(reinterpret_cast<char*>(buf.data()), sz);

        UtocHeaderInfo hdr{};
        if (!ParseUtocHeaderFromBytes(buf, hdr)) {
            AppendLogUI(L"[ERR] Loi doc header .utoc: " + workUtoc);
            continue;
        }

        int shown = 0;
        for (const auto& sw : pendingSwaps) {
            if (sw.idxA >= hdr.entryCount || sw.idxB >= hdr.entryCount) continue;
            size_t olA = hdr.offsetLengthsOffset + static_cast<size_t>(sw.idxA) * 10;
            size_t olB = hdr.offsetLengthsOffset + static_cast<size_t>(sw.idxB) * 10;
            for (size_t i = 0; i < 10; ++i) std::swap(buf[olA + i], buf[olB + i]);

            size_t mA = hdr.chunkMetasOffset + static_cast<size_t>(sw.idxA) * 33;
            size_t mB = hdr.chunkMetasOffset + static_cast<size_t>(sw.idxB) * 33;
            if (mA + 33 <= buf.size() && mB + 33 <= buf.size()) {
                for (size_t i = 0; i < 33; ++i) std::swap(buf[mA + i], buf[mB + i]);
            }
            if (shown < 5) {
                AppendLogUI(L"  [PAIR] " + Utf8ToWide(sw.nameA) + L" <-> " + Utf8ToWide(sw.nameB));
                ++shown;
            }
            ++grandTotal;
        }

        for (const auto& ml : modLogs) AppendLogUI(ml);

        fsUtoc.seekp(0);
        fsUtoc.write(reinterpret_cast<const char*>(buf.data()), buf.size());
        fsUtoc.flush();
        fsUtoc.close();

        if (shadowMode && static_cast<int>(pendingSwaps.size()) >= bestUtocSwaps) {
            bestUtocSwaps = static_cast<int>(pendingSwaps.size());
            bestUtocName = fs::path(utocPath).filename().wstring();
            bestShadowOut = workUtoc;
        }
    }

    if (shadowMode && !bestUtocName.empty()) {
        std::wstring iniPath = (fs::current_path() / L"shadow_config.ini").wstring();
        WritePrivateProfileStringW(L"Shadow", L"TargetUtoc", bestUtocName.c_str(), iniPath.c_str());
        WritePrivateProfileStringW(L"Shadow", L"ShadowUtocPath", bestShadowOut.c_str(), iniPath.c_str());
        WritePrivateProfileStringW(L"Shadow", L"RedirectAfterOpen", L"1", iniPath.c_str());

        HKEY hKey = nullptr;
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\ShadowUtocFilter\\Parameters",
                            0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
            std::wstring ntShadow = L"\\??\\" + bestShadowOut;
            RegSetValueExW(hKey, L"TargetUtoc", 0, REG_SZ, reinterpret_cast<const BYTE*>(bestUtocName.c_str()),
                           static_cast<DWORD>((bestUtocName.size() + 1) * sizeof(wchar_t)));
            RegSetValueExW(hKey, L"ShadowUtocPath", 0, REG_SZ, reinterpret_cast<const BYTE*>(ntShadow.c_str()),
                           static_cast<DWORD>((ntShadow.size() + 1) * sizeof(wchar_t)));
            DWORD redir = 1;
            RegSetValueExW(hKey, L"RedirectAfterOpen", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&redir), sizeof(redir));
            RegCloseKey(hKey);
            AppendLogUI(L"[REG] Da cap nhat Registry cho ShadowUtocFilter.sys (" + bestUtocName + L").");
        }
    }

    // Neu Same-UTOC khong ghep duoc (do skin mac dinh o pakchunk0/1, skin dich o pakchunk10) -> Cross-UTOC ChunkId Swap
    if (grandTotal == 0) {
        struct CrossPatch {
            uint32_t tocIndex;
            uint8_t newChunkIdBytes[12];
            std::string logLine;
        };
        std::map<std::wstring, std::vector<CrossPatch>> patchesByUtoc;

        {
            std::lock_guard<std::mutex> lk(g_dataMutex);
            for (const auto& q : g_queue) {
                if (q.manualSrcId != 0 && q.manualDstId != 0) continue;

                std::string weaponPrefix = WideToUtf8(q.sourceKeyword);
                std::string weaponCode = ToLowerAscii(weaponPrefix);
                weaponCode.erase(std::remove(weaponCode.begin(), weaponCode.end(), '/'), weaponCode.end());
                std::string dstKw = WideToUtf8(q.targetKeyword);

                std::string dstSkinToken;
                {
                    std::string tmp = dstKw;
                    while (!tmp.empty() && tmp.back() == '/') tmp.pop_back();
                    auto sl = tmp.find_last_of('/');
                    dstSkinToken = ToLowerAscii((sl != std::string::npos) ? tmp.substr(sl + 1) : tmp);
                }

                std::string baseDir1 = "/" + weaponCode + "/base/";
                std::string baseDir2 = "/" + weaponCode + "/standard/";
                std::string baseDir3 = "/" + weaponCode + "/s0/";

                std::vector<const ScannedAsset*> srcAll, dstAll;
                for (const auto& a : g_scannedAssets) {
                    if (_wcsicmp(fs::path(a.utocPath).extension().c_str(), L".utoc") != 0) continue;
                    std::string pl = ToLowerAscii(a.path);
                    if (ContainsInsensitive(a.path, dstKw)) {
                        dstAll.push_back(&a);
                    } else if (pl.find(baseDir1) != std::string::npos ||
                               pl.find(baseDir2) != std::string::npos ||
                               pl.find(baseDir3) != std::string::npos) {
                        srcAll.push_back(&a);
                    }
                }

                auto normCross = [&](const std::string& fn, const std::string& stripTok) -> std::string {
                    std::string s = ToLowerAscii(fn);
                    auto eraseAll = [&](const std::string& tok) {
                        if (tok.size() < 2) return;
                        size_t p = 0;
                        while ((p = s.find(tok, p)) != std::string::npos) s.erase(p, tok.size());
                    };
                    eraseAll(stripTok);
                    eraseAll("assaultrifle_");
                    eraseAll("sniperrifle_");
                    eraseAll("submachinegun_");
                    eraseAll("shotgun_");
                    eraseAll("pistol_");
                    eraseAll("heavymachinegun_");
                    eraseAll("lightmachinegun_");
                    eraseAll("standard");
                    eraseAll("default");
                    eraseAll("base");
                    eraseAll("s0");
                    std::string out;
                    for (char c : s) {
                        if (c == '_' && !out.empty() && out.back() == '_') continue;
                        out.push_back(c);
                    }
                    if (!out.empty() && out.front() == '_') out.erase(out.begin());
                    return out;
                };

                std::map<std::string, const ScannedAsset*> dstByNorm;
                for (const auto* da : dstAll) {
                    std::string n = normCross(da->fileName, dstSkinToken);
                    if (!n.empty() && !dstByNorm.count(n)) dstByNorm[n] = da;
                }

                std::set<std::pair<std::wstring, uint32_t>> usedDst;
                int crossPairs = 0;
                for (const auto* sa : srcAll) {
                    std::string sn = normCross(sa->fileName, "");
                    auto it = dstByNorm.find(sn);
                    if (it == dstByNorm.end()) continue;
                    const ScannedAsset* da = it->second;
                    if (sa->chunkType != da->chunkType) continue;
                    if (usedDst.count({ da->utocPath, da->tocIndex })) continue;
                    usedDst.insert({ da->utocPath, da->tocIndex });

                    CrossPatch pSrc{}, pDst{};
                    pSrc.tocIndex = sa->tocIndex;
                    std::memcpy(pSrc.newChunkIdBytes, &da->chunkId, 8);
                    pSrc.newChunkIdBytes[11] = da->chunkType;
                    pSrc.logLine = sa->fileName + " (" + WideToUtf8(fs::path(sa->utocPath).filename().wstring()) + ") <-> " +
                                   da->fileName + " (" + WideToUtf8(fs::path(da->utocPath).filename().wstring()) + ")";

                    pDst.tocIndex = da->tocIndex;
                    std::memcpy(pDst.newChunkIdBytes, &sa->chunkId, 8);
                    pDst.newChunkIdBytes[11] = sa->chunkType;

                    patchesByUtoc[sa->utocPath].push_back(pSrc);
                    patchesByUtoc[da->utocPath].push_back(pDst);
                    ++crossPairs;
                }

                if (crossPairs > 0) {
                    AppendLogUI(L"[CROSS-MOD] " + q.weaponName + L" -> " + q.skinName +
                                L" (cross-utoc paired=" + std::to_wstring(crossPairs) + L" chunks)");
                }
            }
        }

        // Ap dung Cross-UTOC ChunkId Swap + them overflow index vao ChunkIndicesWithoutPerfectHash
        for (const auto& [utocPath, plist] : patchesByUtoc) {
            std::wstring workUtoc = utocPath;
            if (shadowMode) {
                fs::path shadowDir = fs::current_path() / L"shadow_paks";
                fs::create_directories(shadowDir);
                workUtoc = (shadowDir / (fs::path(utocPath).filename().wstring() + L".swapped")).wstring();
                fs::copy_file(utocPath, workUtoc, fs::copy_options::overwrite_existing);
                AppendLogUI(L"[SHADOW-CROSS] " + workUtoc);
            } else {
                std::wstring bakPath = utocPath + L".bak";
                if (!fs::exists(bakPath)) {
                    fs::copy_file(utocPath, bakPath);
                    AppendLogUI(L"[BACKUP] " + bakPath);
                }
            }

            std::ifstream ifs{fs::path(workUtoc), std::ios::binary | std::ios::ate};
            if (!ifs.is_open()) continue;
            size_t sz = static_cast<size_t>(ifs.tellg());
            ifs.seekg(0);
            std::vector<uint8_t> buf(sz);
            ifs.read(reinterpret_cast<char*>(buf.data()), sz);
            ifs.close();

            UtocHeaderInfo hdr{};
            if (!ParseUtocHeaderFromBytes(buf, hdr)) continue;

            std::vector<int32_t> overflowToAdd;
            int shown = 0;
            for (const auto& cp : plist) {
                if (cp.tocIndex >= hdr.entryCount) continue;
                size_t cidPos = hdr.chunkIdsOffset + static_cast<size_t>(cp.tocIndex) * 12;
                // Giu nguyen ChunkIndex (bytes 8..9) va Padding (byte 10), thay 8-byte ChunkId + 1-byte ChunkType
                std::memcpy(buf.data() + cidPos, cp.newChunkIdBytes, 8);
                buf[cidPos + 11] = cp.newChunkIdBytes[11];
                overflowToAdd.push_back(static_cast<int32_t>(cp.tocIndex));
                if (!cp.logLine.empty() && shown < 5) {
                    AppendLogUI(L"  [CROSS-PAIR] " + Utf8ToWide(cp.logLine));
                    ++shown;
                }
                ++grandTotal;
            }

            // Neu Version >= 3 (PerfectHash), chen cac tocIndex vua doi ChunkId vao cuoi mang ChunkIndicesWithoutPerfectHash
            if (hdr.version >= 3 && !overflowToAdd.empty()) {
                uint64_t overflowEnd = hdr.offsetLengthsOffset + static_cast<uint64_t>(hdr.entryCount) * 10 +
                                       static_cast<uint64_t>(hdr.perfectHashSeedsCount) * 4 +
                                       static_cast<uint64_t>(hdr.withoutPerfectHashCount) * 4;
                if (overflowEnd <= buf.size()) {
                    std::vector<uint8_t> insertBytes(overflowToAdd.size() * 4);
                    std::memcpy(insertBytes.data(), overflowToAdd.data(), insertBytes.size());
                    buf.insert(buf.begin() + static_cast<ptrdiff_t>(overflowEnd), insertBytes.begin(), insertBytes.end());

                    uint32_t newOverflowCount = hdr.withoutPerfectHashCount + static_cast<uint32_t>(overflowToAdd.size());
                    std::memcpy(buf.data() + 0x60, &newOverflowCount, 4);
                }
            }

            std::ofstream ofs{fs::path(workUtoc), std::ios::binary | std::ios::trunc};
            ofs.write(reinterpret_cast<const char*>(buf.data()), buf.size());
            ofs.close();
        }
    }

    if (grandTotal == 0) {
        std::lock_guard<std::mutex> lk(g_dataMutex);
        for (const auto& q : g_queue) {
            std::string weaponCode = ToLowerAscii(WideToUtf8(q.sourceKeyword));
            weaponCode.erase(std::remove(weaponCode.begin(), weaponCode.end(), '/'), weaponCode.end());
            std::string dstKw = WideToUtf8(q.targetKeyword);

            std::map<std::wstring, int> srcByUtoc, dstByUtoc;
            std::wstring sampleSrc, sampleDst;
            for (const auto& a : g_scannedAssets) {
                std::string pl = ToLowerAscii(a.path);
                std::string fl = ToLowerAscii(a.fileName);
                std::wstring uname = fs::path(a.utocPath).filename().wstring();
                if (ContainsInsensitive(a.path, dstKw)) {
                    dstByUtoc[uname]++;
                    if (sampleDst.empty()) sampleDst = uname + L" :: " + Utf8ToWide(a.path);
                } else if (pl.find("/" + weaponCode + "/") != std::string::npos &&
                           (pl.find("/base/") != std::string::npos || pl.find("/standard/") != std::string::npos ||
                            fl.rfind(weaponCode + "_base_", 0) == 0 || fl.rfind(weaponCode + "_standard_", 0) == 0 ||
                            fl.rfind(weaponCode + "_s0_", 0) == 0 || fl.rfind("gn_" + weaponCode + "_s0_", 0) == 0)) {
                    srcByUtoc[uname]++;
                    if (sampleSrc.empty()) sampleSrc = uname + L" :: " + Utf8ToWide(a.path);
                }
            }
            AppendLogUI(L"[DIAG] " + q.weaponName + L" -> " + q.skinName);
            for (const auto& [u, c] : srcByUtoc) AppendLogUI(L"  [SRC-UTOC] " + u + L" (" + std::to_wstring(c) + L" files)");
            for (const auto& [u, c] : dstByUtoc) AppendLogUI(L"  [DST-UTOC] " + u + L" (" + std::to_wstring(c) + L" files)");
            if (!sampleSrc.empty()) AppendLogUI(L"  [SAMPLE-SRC] " + sampleSrc);
            if (!sampleDst.empty()) AppendLogUI(L"  [SAMPLE-DST] " + sampleDst);
        }
    }

    AppendLogUI(L"[DONE] Hoan tat Apply (" + std::to_wstring(grandTotal) + L" chunks da swap).");
}

void RestoreBackups() {
    std::wstring paksDir = GetControlText(g_hEditPaks);
    if (paksDir.empty() || !fs::exists(paksDir)) {
        AppendLogUI(L"[ERR] Thu muc Paks khong ton tai.");
        return;
    }
    int count = 0;
    std::error_code ec;
    for (const auto& ent : fs::directory_iterator(paksDir, ec)) {
        if (ent.is_regular_file() && ent.path().extension() == L".bak") {
            fs::path orig = ent.path();
            orig.replace_extension(L"");
            fs::copy_file(ent.path(), orig, fs::copy_options::overwrite_existing, ec);
            if (!ec) {
                AppendLogUI(L"[RESTORE] " + orig.filename().wstring());
                ++count;
            }
        }
    }
    AppendLogUI(count > 0 ? L"[OK] Da khoi phuc xong." : L"[INFO] Khong tim thay file .bak nao.");
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_hwndMain = hwnd;
        g_hFont = CreateFontW(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        auto makeCtrl = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) -> HWND {
            HWND hCtrl = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
            SendMessageW(hCtrl, WM_SETFONT, reinterpret_cast<WPARAM>(g_hFont), TRUE);
            return hCtrl;
        };

        makeCtrl(L"STATIC", L"Thu muc Paks:", 0, 14, 14, 100, 22, 0);
        g_hEditPaks = makeCtrl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 120, 12, 540, 24, IDC_EDIT_PAKS);
        makeCtrl(L"BUTTON", L"Browse...", 0, 670, 11, 100, 26, IDC_BTN_BROWSE);

        makeCtrl(L"STATIC", L"AES Key (Auto):", 0, 14, 46, 100, 22, 0);
        g_hEditAes = makeCtrl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 120, 44, 540, 24, IDC_EDIT_AES);
        makeCtrl(L"BUTTON", L"Quet lai Skin", 0, 670, 43, 100, 26, IDC_BTN_SCAN);

        makeCtrl(L"STATIC", L"Che do Apply:", 0, 14, 78, 100, 22, 0);
        g_hRadioDirect = makeCtrl(L"BUTTON", L"Direct .utoc Swap (Auto .bak)", BS_AUTORADIOBUTTON | WS_GROUP, 120, 77, 230, 22, IDC_RADIO_DIRECT);
        g_hRadioShadow = makeCtrl(L"BUTTON", L"Shadow Mode (Zero Disk Tamper)", BS_AUTORADIOBUTTON, 360, 77, 250, 22, IDC_RADIO_SHADOW);
        SendMessageW(g_hRadioShadow, BM_SETCHECK, BST_CHECKED, 0);

        makeCtrl(L"STATIC", L"1. Chon Vu Khi:", 0, 14, 112, 180, 20, 0);
        g_hListWeapons = makeCtrl(L"LISTBOX", L"", WS_BORDER | WS_VSCROLL | LBS_NOTIFY, 14, 134, 190, 180, IDC_LIST_WEAPONS);

        makeCtrl(L"STATIC", L"2. Skin co san tren may:", 0, 218, 112, 240, 20, 0);
        g_hListSkins = makeCtrl(L"LISTBOX", L"", WS_BORDER | WS_VSCROLL | LBS_NOTIFY, 218, 134, 260, 180, IDC_LIST_SKINS);

        makeCtrl(L"STATIC", L"ChunkId tuy chon (de trong de tu ghep):", 0, 492, 112, 280, 20, 0);
        makeCtrl(L"STATIC", L"Source ID:", 0, 492, 140, 70, 20, 0);
        g_hEditSrcId = makeCtrl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 565, 138, 205, 24, IDC_EDIT_SRC_ID);
        makeCtrl(L"STATIC", L"Target ID:", 0, 492, 174, 70, 20, 0);
        g_hEditDstId = makeCtrl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 565, 172, 205, 24, IDC_EDIT_DST_ID);

        makeCtrl(L"BUTTON", L"Them / Dat Skin >>", 0, 492, 214, 136, 32, IDC_BTN_ADD_MOD);
        makeCtrl(L"BUTTON", L"Xoa mod chon", 0, 634, 214, 136, 32, IDC_BTN_REMOVE_MOD);

        makeCtrl(L"STATIC", L"3. Danh sach Mod se Apply:", 0, 14, 324, 250, 20, 0);
        g_hListQueue = makeCtrl(L"LISTBOX", L"", WS_BORDER | WS_VSCROLL, 14, 346, 756, 110, IDC_LIST_QUEUE);

        makeCtrl(L"BUTTON", L"APPLY MODS", BS_DEFPUSHBUTTON, 14, 466, 200, 34, IDC_BTN_APPLY);
        makeCtrl(L"BUTTON", L"RESTORE ORIGINAL (.bak)", 0, 226, 466, 200, 34, IDC_BTN_RESTORE);

        g_hEditLog = makeCtrl(L"EDIT", L"", WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 14, 510, 756, 110, IDC_EDIT_LOG);

        InitDefaultWeapons();
        for (const auto& w : g_weapons) {
            SendMessageW(g_hListWeapons, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.name.c_str()));
        }
        SendMessageW(g_hListWeapons, LB_SETCURSEL, 0, 0);

        std::wstring aesKey = AutoDetectAesKey();
        SetWindowTextW(g_hEditAes, aesKey.c_str());

        std::wstring detected = AutoDetectPaksDir();
        if (!detected.empty()) {
            SetWindowTextW(g_hEditPaks, detected.c_str());
            AppendLogUI(L"[INIT] Phat hien thu muc Paks: " + detected);
            StartBackgroundScan(detected, aesKey);
        } else {
            AppendLogUI(L"[INIT] Chua tu tim thay thu muc game. Hay bam Browse... chon ShooterGame\\Content\\Paks.");
        }
        return 0;
    }

    case WM_LOG_LINE: {
        auto* p = reinterpret_cast<std::wstring*>(lParam);
        if (p) {
            AppendLogUI(*p);
            delete p;
        }
        return 0;
    }

    case WM_SCAN_DONE: {
        RefreshSkinsForSelectedWeapon();
        return 0;
    }

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);

        if (id == IDC_LIST_WEAPONS && code == LBN_SELCHANGE) {
            RefreshSkinsForSelectedWeapon();
        } else if (id == IDC_BTN_BROWSE) {
            BROWSEINFOW bi{};
            bi.hwndOwner = hwnd;
            bi.lpszTitle = L"Chon thu muc ShooterGame\\Content\\Paks";
            bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
            if (pidl) {
                wchar_t pathBuf[MAX_PATH]{};
                if (SHGetPathFromIDListW(pidl, pathBuf)) {
                    SetWindowTextW(g_hEditPaks, pathBuf);
                    StartBackgroundScan(pathBuf, GetControlText(g_hEditAes));
                }
                CoTaskMemFree(pidl);
            }
        } else if (id == IDC_BTN_SCAN) {
            std::wstring paksDir = GetControlText(g_hEditPaks);
            if (paksDir.empty() || !fs::exists(paksDir)) {
                AppendLogUI(L"[ERR] Thu muc Paks khong hop le.");
            } else {
                StartBackgroundScan(paksDir, GetControlText(g_hEditAes));
            }
        } else if (id == IDC_BTN_ADD_MOD) {
            std::lock_guard<std::mutex> lk(g_dataMutex);
            int wSel = static_cast<int>(SendMessageW(g_hListWeapons, LB_GETCURSEL, 0, 0));
            int sSel = static_cast<int>(SendMessageW(g_hListSkins, LB_GETCURSEL, 0, 0));
            if (wSel < 0 || wSel >= static_cast<int>(g_weapons.size())) return 0;

            const auto& weapon = g_weapons[wSel];
            uint64_t srcId = ParseHexOrDec64(GetControlText(g_hEditSrcId));
            uint64_t dstId = ParseHexOrDec64(GetControlText(g_hEditDstId));

            std::wstring skinName = L"Custom ChunkId";
            std::wstring dstKw;
            std::wstring utocFile;
            if (sSel >= 0 && sSel < static_cast<int>(weapon.skins.size())) {
                skinName = weapon.skins[sSel].displayName;
                dstKw = weapon.skins[sSel].folderKeyword;
                utocFile = weapon.skins[sSel].utocFile;
            } else if (srcId == 0 || dstId == 0) {
                AppendLogUI(L"[WARN] Vu khi nay chua quet duoc skin. Hay chon dung Paks va bam Quet lai Skin.");
                return 0;
            }

            std::wstring srcKw = weapon.basePathPrefix;
            bool replaced = false;
            for (auto& q : g_queue) {
                if (q.weaponName == weapon.name) {
                    q.skinName = skinName;
                    q.sourceKeyword = srcKw;
                    q.targetKeyword = dstKw;
                    q.targetUtoc = utocFile;
                    q.manualSrcId = srcId;
                    q.manualDstId = dstId;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                g_queue.push_back({ weapon.name, skinName, srcKw, dstKw, utocFile, srcId, dstId });
            }
            RefreshQueueList();
        } else if (id == IDC_BTN_REMOVE_MOD) {
            int qSel = static_cast<int>(SendMessageW(g_hListQueue, LB_GETCURSEL, 0, 0));
            if (qSel >= 0 && qSel < static_cast<int>(g_queue.size())) {
                g_queue.erase(g_queue.begin() + qSel);
                RefreshQueueList();
            }
        } else if (id == IDC_BTN_APPLY) {
            ApplyQueuedMods();
        } else if (id == IDC_BTN_RESTORE) {
            RestoreBackups();
        }
        return 0;
    }

    case WM_DESTROY:
        if (g_hFont) DeleteObject(g_hFont);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"ValCosmeticSwapperGuiClass";
    RegisterClassExW(&wc);

    g_hwndMain = CreateWindowExW(
        0, wc.lpszClassName, L"VAL Cosmetic Swapper - Auto Skin Scanner & Modder",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 800, 675,
        nullptr, nullptr, hInstance, nullptr
    );

    ShowWindow(g_hwndMain, nCmdShow);
    UpdateWindow(g_hwndMain);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
