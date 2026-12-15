#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <mutex>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "ntdll.lib")
#endif

namespace {

using NtCreateFileFn = NTSTATUS(NTAPI*)(
    PHANDLE FileHandle,
    ACCESS_MASK DesiredAccess,
    POBJECT_ATTRIBUTES ObjectAttributes,
    PIO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize,
    ULONG FileAttributes,
    ULONG ShareAccess,
    ULONG CreateDisposition,
    ULONG CreateOptions,
    PVOID EaBuffer,
    ULONG EaLength
);

using NtReadFileFn = NTSTATUS(NTAPI*)(
    HANDLE FileHandle,
    HANDLE Event,
    PIO_APC_ROUTINE ApcRoutine,
    PVOID ApcContext,
    PIO_STATUS_BLOCK IoStatusBlock,
    PVOID Buffer,
    ULONG Length,
    PLARGE_INTEGER ByteOffset,
    PULONG Key
);

using NtCloseFn = NTSTATUS(NTAPI*)(HANDLE Handle);

struct UtocLayout {
    uint64_t offsetLengthsStart = 0;
    uint64_t offsetLengthsEnd = 0;
    uint64_t chunkMetasStart = 0;
    uint64_t chunkMetasEnd = 0;
    bool valid = false;
};

struct TrackedHandle {
    uint64_t readCursor = 0;
    uint32_t openSequence = 0;
    bool redirectActive = false;
};

struct InlineHook64 {
    void* target = nullptr;
    uint8_t originalBytes[14]{};
    void* trampoline = nullptr;
    bool installed = false;
};

std::mutex g_mutex;
std::unordered_map<HANDLE, TrackedHandle> g_handles;
std::wstring g_targetUtocName;
std::wstring g_shadowUtocPath;
std::vector<uint8_t> g_shadowData;
UtocLayout g_layout;
uint32_t g_openCounter = 0;
uint32_t g_redirectAfterOpen = 1; // Lan mo thu 1 thuong la sig/hash check, lan >= 2 la IoStore mount

InlineHook64 g_hookCreateFile;
InlineHook64 g_hookReadFile;
InlineHook64 g_hookClose;

NtCreateFileFn g_origNtCreateFile = nullptr;
NtReadFileFn g_origNtReadFile = nullptr;
NtCloseFn g_origNtClose = nullptr;

bool ParseUtocLayout(const std::vector<uint8_t>& buf, UtocLayout& out) {
    if (buf.size() < 144) return false;
    if (std::memcmp(buf.data(), "-==--==--==--==-", 16) != 0) return false;

    auto readU32 = [&](size_t off) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, buf.data() + off, sizeof(v));
        return v;
    };

    uint8_t version = buf[0x10];
    uint32_t headerSize = readU32(0x14);
    uint32_t entryCount = readU32(0x18);
    uint32_t compBlockCount = readU32(0x1C);
    uint32_t compBlockSize = readU32(0x20);
    uint32_t compMethodCount = readU32(0x24);
    uint32_t compMethodLen = readU32(0x28);
    uint32_t dirIndexSize = readU32(0x30);
    uint8_t containerFlags = buf[0x50];
    uint32_t perfectHashSeedsCount = readU32(0x54);
    uint32_t withoutPerfectHashCount = readU32(0x60);

    uint64_t off = headerSize;
    off += static_cast<uint64_t>(entryCount) * 12; // ChunkIds

    out.offsetLengthsStart = off;
    off += static_cast<uint64_t>(entryCount) * 10;
    out.offsetLengthsEnd = off;

    if (version >= 3) {
        off += static_cast<uint64_t>(perfectHashSeedsCount) * 4;
        off += static_cast<uint64_t>(withoutPerfectHashCount) * 4;
    }
    off += static_cast<uint64_t>(compBlockCount) * compBlockSize;
    off += static_cast<uint64_t>(compMethodCount) * compMethodLen;
    if ((containerFlags & 0x04) != 0 && off + 4 <= buf.size()) {
        int32_t hashSize = 0;
        std::memcpy(&hashSize, buf.data() + off, 4);
        off += 4;
        if (hashSize > 0 && hashSize <= 4096) {
            off += static_cast<uint64_t>(hashSize) * 2;
        }
        off += static_cast<uint64_t>(compBlockCount) * 20;
    }
    off += dirIndexSize;

    out.chunkMetasStart = off;
    out.chunkMetasEnd = off + static_cast<uint64_t>(entryCount) * 33;
    out.valid = (out.chunkMetasEnd <= buf.size());
    return out.valid;
}

void LoadShadowConfig(HMODULE selfModule) {
    wchar_t modPath[MAX_PATH]{};
    GetModuleFileNameW(selfModule, modPath, MAX_PATH);
    std::wstring dir(modPath);
    auto slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash + 1);

    std::wstring iniPath = dir + L"shadow_config.ini";
    wchar_t targetBuf[260]{};
    wchar_t shadowBuf[MAX_PATH]{};
    GetPrivateProfileStringW(L"Shadow", L"TargetUtoc", L"pakchunk0-WindowsClient.utoc", targetBuf, 260, iniPath.c_str());
    GetPrivateProfileStringW(L"Shadow", L"ShadowUtocPath", L"", shadowBuf, MAX_PATH, iniPath.c_str());
    g_redirectAfterOpen = GetPrivateProfileIntW(L"Shadow", L"RedirectAfterOpen", 1, iniPath.c_str());

    g_targetUtocName = targetBuf;
    g_shadowUtocPath = shadowBuf;

    if (!g_shadowUtocPath.empty()) {
        HANDLE hFile = CreateFileW(g_shadowUtocPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(hFile, &sz) && sz.QuadPart > 0) {
                g_shadowData.resize(static_cast<size_t>(sz.QuadPart));
                DWORD readBytes = 0;
                ReadFile(hFile, g_shadowData.data(), static_cast<DWORD>(g_shadowData.size()), &readBytes, nullptr);
                ParseUtocLayout(g_shadowData, g_layout);
            }
            CloseHandle(hFile);
        }
    }
}

bool EndsWithInsensitive(const std::wstring& full, const std::wstring& suffix) {
    if (full.size() < suffix.size()) return false;
    return _wcsicmp(full.c_str() + (full.size() - suffix.size()), suffix.c_str()) == 0;
}

void WriteAbsJump64(uint8_t* dst, void* targetAddr) {
    dst[0] = 0x48;
    dst[1] = 0xB8; // mov rax, imm64
    std::memcpy(dst + 2, &targetAddr, 8);
    dst[10] = 0xFF;
    dst[11] = 0xE0; // jmp rax
    dst[12] = 0x90;
    dst[13] = 0x90;
}

bool InstallHook64(InlineHook64& hook, void* target, void* detour, void** origOut) {
    if (!target || hook.installed) return false;
    hook.target = target;
    std::memcpy(hook.originalBytes, target, 14);

    // Cap phat trampoline (14 bytes goc + 14 bytes jump ve target+14)
    uint8_t* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;
    std::memcpy(tramp, hook.originalBytes, 14);
    WriteAbsJump64(tramp + 14, static_cast<uint8_t*>(target) + 14);
    hook.trampoline = tramp;
    *origOut = tramp;

    DWORD oldProt = 0;
    if (!VirtualProtect(target, 14, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    WriteAbsJump64(static_cast<uint8_t*>(target), detour);
    VirtualProtect(target, 14, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), target, 14);

    hook.installed = true;
    return true;
}

void RemoveHook64(InlineHook64& hook) {
    if (!hook.installed || !hook.target) return;
    DWORD oldProt = 0;
    if (VirtualProtect(hook.target, 14, PAGE_EXECUTE_READWRITE, &oldProt)) {
        std::memcpy(hook.target, hook.originalBytes, 14);
        VirtualProtect(hook.target, 14, oldProt, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), hook.target, 14);
    }
    if (hook.trampoline) {
        VirtualFree(hook.trampoline, 0, MEM_RELEASE);
        hook.trampoline = nullptr;
    }
    hook.installed = false;
}

NTSTATUS NTAPI HookedNtCreateFile(
    PHANDLE FileHandle,
    ACCESS_MASK DesiredAccess,
    POBJECT_ATTRIBUTES ObjectAttributes,
    PIO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize,
    ULONG FileAttributes,
    ULONG ShareAccess,
    ULONG CreateDisposition,
    ULONG CreateOptions,
    PVOID EaBuffer,
    ULONG EaLength
) {
    NTSTATUS status = g_origNtCreateFile(
        FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
        AllocationSize, FileAttributes, ShareAccess, CreateDisposition,
        CreateOptions, EaBuffer, EaLength
    );

    if (NT_SUCCESS(status) && FileHandle && *FileHandle && ObjectAttributes && ObjectAttributes->ObjectName && ObjectAttributes->ObjectName->Buffer) {
        std::wstring objName(ObjectAttributes->ObjectName->Buffer, ObjectAttributes->ObjectName->Length / sizeof(wchar_t));
        if (!g_targetUtocName.empty() && EndsWithInsensitive(objName, g_targetUtocName)) {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_openCounter++;
            TrackedHandle th;
            th.openSequence = g_openCounter;
            th.redirectActive = (g_openCounter > g_redirectAfterOpen) && !g_shadowData.empty();
            g_handles[*FileHandle] = th;
        }
    }
    return status;
}

NTSTATUS NTAPI HookedNtReadFile(
    HANDLE FileHandle,
    HANDLE Event,
    PIO_APC_ROUTINE ApcRoutine,
    PVOID ApcContext,
    PIO_STATUS_BLOCK IoStatusBlock,
    PVOID Buffer,
    ULONG Length,
    PLARGE_INTEGER ByteOffset,
    PULONG Key
) {
    NTSTATUS status = g_origNtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset, Key);
    if (!NT_SUCCESS(status) || !Buffer || Length == 0) return status;

    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_handles.find(FileHandle);
    if (it == g_handles.end()) return status;

    uint64_t readStart = ByteOffset ? static_cast<uint64_t>(ByteOffset->QuadPart) : it->second.readCursor;
    uint64_t bytesRead = (IoStatusBlock) ? static_cast<uint64_t>(IoStatusBlock->Information) : Length;
    it->second.readCursor = readStart + bytesRead;

    if (!it->second.redirectActive || !g_layout.valid) return status;

    uint64_t readEnd = readStart + bytesRead;
    auto patchOverlap = [&](uint64_t regionStart, uint64_t regionEnd) {
        uint64_t ovStart = (readStart > regionStart) ? readStart : regionStart;
        uint64_t ovEnd = (readEnd < regionEnd) ? readEnd : regionEnd;
        if (ovStart < ovEnd && ovEnd <= g_shadowData.size()) {
            std::memcpy(
                static_cast<uint8_t*>(Buffer) + (ovStart - readStart),
                g_shadowData.data() + ovStart,
                static_cast<size_t>(ovEnd - ovStart)
            );
        }
    };

    patchOverlap(g_layout.offsetLengthsStart, g_layout.offsetLengthsEnd);
    patchOverlap(g_layout.chunkMetasStart, g_layout.chunkMetasEnd);

    return status;
}

NTSTATUS NTAPI HookedNtClose(HANDLE Handle) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_handles.erase(Handle);
    }
    return g_origNtClose(Handle);
}

DWORD WINAPI InitThread(LPVOID param) {
    HMODULE self = static_cast<HMODULE>(param);
    LoadShadowConfig(self);

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        InstallHook64(g_hookCreateFile, reinterpret_cast<void*>(GetProcAddress(ntdll, "NtCreateFile")), reinterpret_cast<void*>(&HookedNtCreateFile), reinterpret_cast<void**>(&g_origNtCreateFile));
        InstallHook64(g_hookReadFile, reinterpret_cast<void*>(GetProcAddress(ntdll, "NtReadFile")), reinterpret_cast<void*>(&HookedNtReadFile), reinterpret_cast<void**>(&g_origNtReadFile));
        InstallHook64(g_hookClose, reinterpret_cast<void*>(GetProcAddress(ntdll, "NtClose")), reinterpret_cast<void*>(&HookedNtClose), reinterpret_cast<void**>(&g_origNtClose));
    }
    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, InitThread, hModule, 0, nullptr);
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        RemoveHook64(g_hookCreateFile);
        RemoveHook64(g_hookReadFile);
        RemoveHook64(g_hookClose);
    }
    return TRUE;
}
