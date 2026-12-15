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
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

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

struct ChunkPair {
    uint64_t sourceId = 0;
    uint64_t targetId = 0;
    int chunkType = -1; // -1 = any
};

struct SkinOption {
    std::wstring name;
    std::wstring keyword;
    std::vector<ChunkPair> pairs;
};

struct WeaponEntry {
    std::wstring name;
    std::wstring defaultKeyword;
    std::vector<SkinOption> skins;
};

struct QueuedMod {
    std::wstring weaponName;
    std::wstring skinName;
    std::wstring sourceKeyword;
    std::wstring targetKeyword;
    uint64_t manualSrcId = 0;
    uint64_t manualDstId = 0;
};

struct ScannedAsset {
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

std::vector<WeaponEntry> g_weapons;
std::vector<QueuedMod> g_queue;
std::vector<ScannedAsset> g_scannedAssets;
std::wstring g_scannedUtocPath;

void AppendLog(const std::wstring& msg) {
    if (!g_hEditLog) return;
    int len = GetWindowTextLengthW(g_hEditLog);
    SendMessageW(g_hEditLog, EM_SETSEL, len, len);
    std::wstring line = msg + L"\r\n";
    SendMessageW(g_hEditLog, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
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
    if (h.size() >= 2 && (h[0] == '0' && (h[1] == 'x' || h[1] == 'X'))) {
        h = h.substr(2);
    }
    if (h.size() != 64) return false;
    keyOut.resize(32);
    for (size_t i = 0; i < 32; ++i) {
        keyOut[i] = static_cast<uint8_t>(std::stoul(h.substr(i * 2, 2), nullptr, 16));
    }
    return true;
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
                if (fs::exists(p)) return p.wstring();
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
        { L"Vandal", L"Guns/Rifles/AK/Base", {
            { L"Prime Vandal", L"Guns/Rifles/AK/Prime", {} },
            { L"Reaver Vandal", L"Guns/Rifles/AK/Reaver", {} },
            { L"Kuronami Vandal", L"Guns/Rifles/AK/Kuronami", {} },
            { L"Prelude to Chaos Vandal", L"Guns/Rifles/AK/Chaos", {} },
            { L"RGX 11z Pro Vandal", L"Guns/Rifles/AK/RGX", {} },
            { L"Araxys Vandal", L"Guns/Rifles/AK/Araxys", {} }
        }},
        { L"Phantom", L"Guns/Rifles/Carbine/Base", {
            { L"Oni Phantom", L"Guns/Rifles/Carbine/Oni", {} },
            { L"Recon Phantom", L"Guns/Rifles/Carbine/Recon", {} },
            { L"Protocol 781-A Phantom", L"Guns/Rifles/Carbine/Protocol", {} },
            { L"Mystbloom Phantom", L"Guns/Rifles/Carbine/Mystbloom", {} },
            { L"Champions Phantom", L"Guns/Rifles/Carbine/Champions", {} }
        }},
        { L"Operator", L"Guns/Sniper/Boltsniper/Base", {
            { L"Reaver Operator", L"Guns/Sniper/Boltsniper/Reaver", {} },
            { L"Elderflame Operator", L"Guns/Sniper/Boltsniper/Dragon", {} },
            { L"Araxys Operator", L"Guns/Sniper/Boltsniper/Araxys", {} },
            { L"Ion Operator", L"Guns/Sniper/Boltsniper/Ion", {} }
        }},
        { L"Sheriff", L"Guns/Sidearm/Revolver/Base", {
            { L"Singularity Sheriff", L"Guns/Sidearm/Revolver/Singularity", {} },
            { L"Kuronami Sheriff", L"Guns/Sidearm/Revolver/Kuronami", {} },
            { L"Ion Sheriff", L"Guns/Sidearm/Revolver/Ion", {} },
            { L"Neo Frontier Sheriff", L"Guns/Sidearm/Revolver/NeoFrontier", {} }
        }},
        { L"Ghost", L"Guns/Sidearm/Luger/Base", {
            { L"Sovereign Ghost", L"Guns/Sidearm/Luger/Sovereign", {} },
            { L"Gaia's Vengeance Ghost", L"Guns/Sidearm/Luger/Gaia", {} },
            { L"Xerofang Ghost", L"Guns/Sidearm/Luger/Xerofang", {} }
        }},
        { L"Spectre", L"Guns/SMGs/MP5/Base", {
            { L"Protocol Spectre", L"Guns/SMGs/MP5/Protocol", {} },
            { L"Prime Spectre", L"Guns/SMGs/MP5/Prime", {} },
            { L"Kuronami Spectre", L"Guns/SMGs/MP5/Kuronami", {} }
        }},
        { L"Melee / Knife", L"Equippables/Melee/Base", {
            { L"Kuronami no Yaiba", L"Equippables/Melee/Kuronami", {} },
            { L"Xenohunter Knife", L"Equippables/Melee/Xenohunter", {} },
            { L"RGX Butterfly / Blade", L"Equippables/Melee/RGX", {} },
            { L"Champions Karambit", L"Equippables/Melee/Champions", {} }
        }}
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

bool ScanUtocDirectory(const std::wstring& utocPath, const std::wstring& aesHex) {
    std::ifstream ifs(fs::path(utocPath), std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        AppendLog(L"[ERR] Khong mo duoc file: " + utocPath);
        return false;
    }
    size_t fileSize = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0);
    std::vector<uint8_t> buf(fileSize);
    ifs.read(reinterpret_cast<char*>(buf.data()), fileSize);

    UtocHeaderInfo hdr{};
    if (!ParseUtocHeaderFromBytes(buf, hdr)) {
        AppendLog(L"[ERR] File .utoc khong hop le.");
        return false;
    }
    if (hdr.dirIndexSize == 0 || hdr.dirIndexOffset + hdr.dirIndexSize > buf.size()) {
        AppendLog(L"[ERR] File .utoc khong chua DirectoryIndex.");
        return false;
    }

    std::vector<uint8_t> dirBytes(buf.begin() + hdr.dirIndexOffset, buf.begin() + hdr.dirIndexOffset + hdr.dirIndexSize);
    if ((hdr.containerFlags & 2) != 0) {
        std::vector<uint8_t> key;
        if (!ParseHexKey32(aesHex, key)) {
            AppendLog(L"[ERR] .utoc bi ma hoa AES. Hay nhap AES Key 64 ky tu hex.");
            return false;
        }
        if (!DecryptAesEcb(key, dirBytes)) {
            AppendLog(L"[ERR] Giai ma AES that bai.");
            return false;
        }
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
    if (dirCount <= 0 || dirCount > 500000) {
        AppendLog(L"[ERR] Sai AES Key hoac sai cau truc DirectoryIndex.");
        return false;
    }

    struct DirNode { uint32_t nameIdx, firstChild, nextSibling, firstFile; };
    struct FileNode { uint32_t nameIdx, nextFile, userData; };

    std::vector<DirNode> dirs(dirCount);
    for (int32_t i = 0; i < dirCount; ++i) {
        dirs[i] = { readU32(), readU32(), readU32(), readU32() };
    }
    int32_t fileCount = readI32();
    std::vector<FileNode> files(fileCount);
    for (int32_t i = 0; i < fileCount; ++i) {
        files[i] = { readU32(), readU32(), readU32() };
    }
    int32_t strCount = readI32();
    std::vector<std::string> strings(strCount);
    for (int32_t i = 0; i < strCount; ++i) {
        strings[i] = readFString();
    }

    g_scannedAssets.clear();
    g_scannedUtocPath = utocPath;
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
                g_scannedAssets.push_back({ curPath + "/" + fname, fname, tocIdx, cid, ctype });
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

    AppendLog(L"[OK] Da quet " + std::to_wstring(g_scannedAssets.size()) + L" assets tu " + fs::path(utocPath).filename().wstring());
    return true;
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

bool ContainsInsensitive(const std::string& hay, const std::string& needle) {
    if (needle.empty()) return false;
    auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                          [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
    return it != hay.end();
}

void RefreshSkinsForSelectedWeapon() {
    SendMessageW(g_hListSkins, LB_RESETCONTENT, 0, 0);
    int sel = static_cast<int>(SendMessageW(g_hListWeapons, LB_GETCURSEL, 0, 0));
    if (sel < 0 || sel >= static_cast<int>(g_weapons.size())) return;
    for (const auto& sk : g_weapons[sel].skins) {
        SendMessageW(g_hListSkins, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(sk.name.c_str()));
    }
    SendMessageW(g_hListSkins, LB_SETCURSEL, 0, 0);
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

void ApplyQueuedMods() {
    std::wstring paksDir = GetControlText(g_hEditPaks);
    if (paksDir.empty() || !fs::exists(paksDir)) {
        AppendLog(L"[ERR] Thu muc Paks khong ton tai.");
        return;
    }
    if (g_queue.empty()) {
        AppendLog(L"[WARN] Danh sach mod dang trong. Hay chon vu khi + skin va bam Add Mod.");
        return;
    }

    std::wstring utocPath = !g_scannedUtocPath.empty() ? g_scannedUtocPath : FindPrimaryUtoc(paksDir);
    if (utocPath.empty()) {
        AppendLog(L"[ERR] Khong tim thay file .utoc nao trong thu muc Paks.");
        return;
    }

    bool shadowMode = (SendMessageW(g_hRadioShadow, BM_GETCHECK, 0, 0) == BST_CHECKED);
    std::wstring workUtoc = utocPath;

    if (shadowMode) {
        fs::path shadowDir = fs::current_path() / L"shadow_paks";
        fs::create_directories(shadowDir);
        workUtoc = (shadowDir / (fs::path(utocPath).filename().wstring() + L".swapped")).wstring();
        fs::copy_file(utocPath, workUtoc, fs::copy_options::overwrite_existing);
        AppendLog(L"[SHADOW] Da tao ban sao shadow: " + workUtoc);
    } else {
        std::wstring bakPath = utocPath + L".bak";
        if (!fs::exists(bakPath)) {
            fs::copy_file(utocPath, bakPath);
            AppendLog(L"[BACKUP] Da tao backup: " + bakPath);
        }
    }

    std::fstream fsUtoc(fs::path(workUtoc), std::ios::in | std::ios::out | std::ios::binary);
    if (!fsUtoc.is_open()) {
        AppendLog(L"[ERR] Khong mo duoc file de ghi: " + workUtoc + L" (thu Run as Administrator).");
        return;
    }

    fsUtoc.seekg(0, std::ios::end);
    size_t sz = static_cast<size_t>(fsUtoc.tellg());
    fsUtoc.seekg(0);
    std::vector<uint8_t> buf(sz);
    fsUtoc.read(reinterpret_cast<char*>(buf.data()), sz);

    UtocHeaderInfo hdr{};
    if (!ParseUtocHeaderFromBytes(buf, hdr)) {
        AppendLog(L"[ERR] Loi doc header .utoc.");
        return;
    }

    auto swapEntries = [&](uint32_t idxA, uint32_t idxB) {
        if (idxA >= hdr.entryCount || idxB >= hdr.entryCount) return;
        size_t olA = hdr.offsetLengthsOffset + static_cast<size_t>(idxA) * 10;
        size_t olB = hdr.offsetLengthsOffset + static_cast<size_t>(idxB) * 10;
        for (size_t i = 0; i < 10; ++i) std::swap(buf[olA + i], buf[olB + i]);

        size_t mA = hdr.chunkMetasOffset + static_cast<size_t>(idxA) * 33;
        size_t mB = hdr.chunkMetasOffset + static_cast<size_t>(idxB) * 33;
        if (mA + 33 <= buf.size() && mB + 33 <= buf.size()) {
            for (size_t i = 0; i < 33; ++i) std::swap(buf[mA + i], buf[mB + i]);
        }
    };

    int totalSwapped = 0;
    for (const auto& q : g_queue) {
        if (q.manualSrcId != 0 && q.manualDstId != 0) {
            std::vector<uint32_t> sIdx, dIdx;
            for (uint32_t i = 0; i < hdr.entryCount; ++i) {
                uint64_t cid = 0;
                std::memcpy(&cid, buf.data() + hdr.chunkIdsOffset + static_cast<size_t>(i) * 12, 8);
                if (cid == q.manualSrcId) sIdx.push_back(i);
                if (cid == q.manualDstId) dIdx.push_back(i);
            }
            size_t cnt = std::min(sIdx.size(), dIdx.size());
            for (size_t k = 0; k < cnt; ++k) {
                swapEntries(sIdx[k], dIdx[k]);
                ++totalSwapped;
            }
            AppendLog(L"[MOD] " + q.weaponName + L" -> " + q.skinName + L" (" + std::to_wstring(cnt) + L" chunks)");
        } else {
            if (g_scannedAssets.empty()) {
                AppendLog(L"[WARN] Can Scan .utoc (co AES Key) hoac nhap ChunkId cho " + q.weaponName);
                continue;
            }
            std::string srcKw = WideToUtf8(q.sourceKeyword);
            std::string dstKw = WideToUtf8(q.targetKeyword);
            std::vector<const ScannedAsset*> srcList, dstList;
            for (const auto& a : g_scannedAssets) {
                if (ContainsInsensitive(a.path, srcKw)) srcList.push_back(&a);
                if (ContainsInsensitive(a.path, dstKw)) dstList.push_back(&a);
            }
            int pairs = 0;
            for (const auto* sa : srcList) {
                for (const auto* da : dstList) {
                    if (sa->chunkType == da->chunkType && (sa->fileName == da->fileName ||
                        (sa->fileName.find("Mesh") != std::string::npos && da->fileName.find("Mesh") != std::string::npos) ||
                        (sa->fileName.find("MI") != std::string::npos && da->fileName.find("MI") != std::string::npos))) {
                        swapEntries(sa->tocIndex, da->tocIndex);
                        ++pairs;
                        ++totalSwapped;
                        break;
                    }
                }
            }
            AppendLog(L"[MOD] " + q.weaponName + L" -> " + q.skinName + L" (auto-paired " + std::to_wstring(pairs) + L" chunks)");
        }
    }

    fsUtoc.seekp(0);
    fsUtoc.write(reinterpret_cast<const char*>(buf.data()), buf.size());
    fsUtoc.flush();
    fsUtoc.close();

    if (shadowMode) {
        std::wstring utocName = fs::path(utocPath).filename().wstring();
        std::wstring iniPath = (fs::current_path() / L"shadow_config.ini").wstring();
        WritePrivateProfileStringW(L"Shadow", L"TargetUtoc", utocName.c_str(), iniPath.c_str());
        WritePrivateProfileStringW(L"Shadow", L"ShadowUtocPath", workUtoc.c_str(), iniPath.c_str());
        WritePrivateProfileStringW(L"Shadow", L"RedirectAfterOpen", L"1", iniPath.c_str());

        HKEY hKey = nullptr;
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\ShadowUtocFilter\\Parameters",
                            0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
            std::wstring ntShadow = L"\\??\\" + workUtoc;
            RegSetValueExW(hKey, L"TargetUtoc", 0, REG_SZ, reinterpret_cast<const BYTE*>(utocName.c_str()),
                           static_cast<DWORD>((utocName.size() + 1) * sizeof(wchar_t)));
            RegSetValueExW(hKey, L"ShadowUtocPath", 0, REG_SZ, reinterpret_cast<const BYTE*>(ntShadow.c_str()),
                           static_cast<DWORD>((ntShadow.size() + 1) * sizeof(wchar_t)));
            DWORD redir = 1;
            RegSetValueExW(hKey, L"RedirectAfterOpen", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&redir), sizeof(redir));
            RegCloseKey(hKey);
            AppendLog(L"[REG] Da cap nhat Registry cho ShadowUtocFilter.sys.");
        } else {
            AppendLog(L"[INFO] Bo qua ghi Registry Kernel (can quyen Admin neu dung Minifilter).");
        }
    }

    AppendLog(L"[DONE] Hoan tat Apply (" + std::to_wstring(totalSwapped) + L" chunks da swap).");
}

void RestoreBackups() {
    std::wstring paksDir = GetControlText(g_hEditPaks);
    if (paksDir.empty() || !fs::exists(paksDir)) {
        AppendLog(L"[ERR] Thu muc Paks khong ton tai.");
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
                AppendLog(L"[RESTORE] " + orig.filename().wstring());
                ++count;
            }
        }
    }
    AppendLog(count > 0 ? L"[OK] Da khoi phuc xong." : L"[INFO] Khong tim thay file .bak nao.");
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_hFont = CreateFontW(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        auto makeCtrl = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) -> HWND {
            HWND hCtrl = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
            SendMessageW(hCtrl, WM_SETFONT, reinterpret_cast<WPARAM>(g_hFont), TRUE);
            return hCtrl;
        };

        makeCtrl(L"STATIC", L"Thu muc Paks:", 0, 14, 14, 100, 22, 0);
        g_hEditPaks = makeCtrl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 120, 12, 470, 24, IDC_EDIT_PAKS);
        makeCtrl(L"BUTTON", L"Browse...", 0, 600, 11, 90, 26, IDC_BTN_BROWSE);

        makeCtrl(L"STATIC", L"AES Key (Hex):", 0, 14, 46, 100, 22, 0);
        g_hEditAes = makeCtrl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 120, 44, 470, 24, IDC_EDIT_AES);
        makeCtrl(L"BUTTON", L"Scan .utoc", 0, 600, 43, 90, 26, IDC_BTN_SCAN);

        makeCtrl(L"STATIC", L"Che do Apply:", 0, 14, 78, 100, 22, 0);
        g_hRadioDirect = makeCtrl(L"BUTTON", L"Direct .utoc Swap (Auto .bak)", BS_AUTORADIOBUTTON | WS_GROUP, 120, 77, 230, 22, IDC_RADIO_DIRECT);
        g_hRadioShadow = makeCtrl(L"BUTTON", L"Shadow Mode (Zero Disk Tamper)", BS_AUTORADIOBUTTON, 360, 77, 250, 22, IDC_RADIO_SHADOW);
        SendMessageW(g_hRadioShadow, BM_SETCHECK, BST_CHECKED, 0);

        makeCtrl(L"STATIC", L"1. Chon Vu Khi:", 0, 14, 112, 180, 20, 0);
        g_hListWeapons = makeCtrl(L"LISTBOX", L"", WS_BORDER | WS_VSCROLL | LBS_NOTIFY, 14, 134, 190, 180, IDC_LIST_WEAPONS);

        makeCtrl(L"STATIC", L"2. Chon Skin:", 0, 218, 112, 230, 20, 0);
        g_hListSkins = makeCtrl(L"LISTBOX", L"", WS_BORDER | WS_VSCROLL | LBS_NOTIFY, 218, 134, 240, 180, IDC_LIST_SKINS);

        makeCtrl(L"STATIC", L"Hoac ChunkId tuy chon (bo trong neu dung Auto-Pair):", 0, 472, 112, 300, 20, 0);
        makeCtrl(L"STATIC", L"Source ID:", 0, 472, 140, 75, 20, 0);
        g_hEditSrcId = makeCtrl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 550, 138, 220, 24, IDC_EDIT_SRC_ID);
        makeCtrl(L"STATIC", L"Target ID:", 0, 472, 174, 75, 20, 0);
        g_hEditDstId = makeCtrl(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 550, 172, 220, 24, IDC_EDIT_DST_ID);

        makeCtrl(L"BUTTON", L"Them / Dat Skin >>", 0, 472, 214, 145, 32, IDC_BTN_ADD_MOD);
        makeCtrl(L"BUTTON", L"Xoa khoi danh sach", 0, 625, 214, 145, 32, IDC_BTN_REMOVE_MOD);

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
        RefreshSkinsForSelectedWeapon();

        std::wstring detected = AutoDetectPaksDir();
        if (!detected.empty()) {
            SetWindowTextW(g_hEditPaks, detected.c_str());
            AppendLog(L"[INIT] Phat hien thu muc Paks: " + detected);
        } else {
            AppendLog(L"[INIT] Hay chon thu muc ShooterGame\\Content\\Paks.");
        }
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
                }
                CoTaskMemFree(pidl);
            }
        } else if (id == IDC_BTN_SCAN) {
            std::wstring paksDir = GetControlText(g_hEditPaks);
            if (paksDir.empty() || !fs::exists(paksDir)) {
                AppendLog(L"[ERR] Thu muc Paks khong hop le.");
            } else {
                std::wstring utoc = FindPrimaryUtoc(paksDir);
                if (utoc.empty()) {
                    AppendLog(L"[ERR] Khong tim thay file .utoc trong thu muc Paks.");
                } else {
                    ScanUtocDirectory(utoc, GetControlText(g_hEditAes));
                }
            }
        } else if (id == IDC_BTN_ADD_MOD) {
            int wSel = static_cast<int>(SendMessageW(g_hListWeapons, LB_GETCURSEL, 0, 0));
            int sSel = static_cast<int>(SendMessageW(g_hListSkins, LB_GETCURSEL, 0, 0));
            if (wSel < 0 || sSel < 0) return 0;

            const auto& weapon = g_weapons[wSel];
            const auto& skin = weapon.skins[sSel];
            uint64_t srcId = ParseHexOrDec64(GetControlText(g_hEditSrcId));
            uint64_t dstId = ParseHexOrDec64(GetControlText(g_hEditDstId));

            bool replaced = false;
            for (auto& q : g_queue) {
                if (q.weaponName == weapon.name) {
                    q.skinName = skin.name;
                    q.sourceKeyword = weapon.defaultKeyword;
                    q.targetKeyword = skin.keyword;
                    q.manualSrcId = srcId;
                    q.manualDstId = dstId;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                g_queue.push_back({ weapon.name, skin.name, weapon.defaultKeyword, skin.keyword, srcId, dstId });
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
        0, wc.lpszClassName, L"VAL Cosmetic Swapper - Setting & Skin Modder",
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
