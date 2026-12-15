#include <fltKernel.h>
#include <dontuse.h>
#include <suppress.h>
#include <ntstrsafe.h>

#pragma prefast(disable:__WARNING_ENCODE_MEMBER_FUNCTION_POINTER, "Not valid for kernel mode drivers")

#define SHADOW_POOL_TAG 'wShS'
#define UTOC_HEADER_SIZE 144

typedef struct _UTOC_LAYOUT {
    ULONGLONG OffsetLengthsStart;
    ULONGLONG OffsetLengthsEnd;
    ULONGLONG ChunkMetasStart;
    ULONGLONG ChunkMetasEnd;
    BOOLEAN Valid;
} UTOC_LAYOUT, *PUTOC_LAYOUT;

typedef struct _SHADOW_STREAM_CTX {
    BOOLEAN RedirectActive;
    ULONG OpenSeq;
} SHADOW_STREAM_CTX, *PSHADOW_STREAM_CTX;

static PFLT_FILTER g_FilterHandle = NULL;
static KSPIN_LOCK g_StateLock;
static LONG g_OpenCounter = 0;

static WCHAR g_TargetUtoc[260] = L"pakchunk0-WindowsClient.utoc";
static WCHAR g_ShadowUtocPath[520] = { 0 };
static ULONG g_RedirectAfterOpen = 1;

static PUCHAR g_ShadowBuffer = NULL;
static SIZE_T g_ShadowSize = 0;
static UTOC_LAYOUT g_Layout = { 0 };

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath);
NTSTATUS ShadowUnload(_In_ FLT_FILTER_UNLOAD_FLAGS Flags);

FLT_PREOP_CALLBACK_STATUS PreCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
);

FLT_POSTOP_CALLBACK_STATUS PostCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_opt_ PVOID CompletionContext,
    _In_ FLT_POST_OPERATION_FLAGS Flags
);

FLT_PREOP_CALLBACK_STATUS PreRead(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
);

FLT_POSTOP_CALLBACK_STATUS PostRead(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_opt_ PVOID CompletionContext,
    _In_ FLT_POST_OPERATION_FLAGS Flags
);

VOID CleanupStreamHandleContext(_In_ PFLT_CONTEXT Context, _In_ FLT_CONTEXT_TYPE ContextType);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, ShadowUnload)
#endif

static BOOLEAN EndsWithInsensitiveUnicode(_In_ PCUNICODE_STRING Full, _In_ PCWSTR Suffix) {
    SIZE_T sufLen = wcslen(Suffix);
    USHORT fullChars = Full->Length / sizeof(WCHAR);
    if (fullChars < sufLen) return FALSE;
    UNICODE_STRING tail;
    tail.Buffer = Full->Buffer + (fullChars - sufLen);
    tail.Length = (USHORT)(sufLen * sizeof(WCHAR));
    tail.MaximumLength = tail.Length;
    UNICODE_STRING sufStr;
    RtlInitUnicodeString(&sufStr, Suffix);
    return RtlEqualUnicodeString(&tail, &sufStr, TRUE);
}

static BOOLEAN ParseUtocLayout(_In_reads_bytes_(Size) const UCHAR* Buf, _In_ SIZE_T Size, _Out_ PUTOC_LAYOUT Out) {
    static const CHAR Magic[16] = "-==--==--==--==-";
    RtlZeroMemory(Out, sizeof(UTOC_LAYOUT));
    if (Size < UTOC_HEADER_SIZE) return FALSE;
    if (RtlCompareMemory(Buf, Magic, 16) != 16) return FALSE;

    UCHAR version = Buf[0x10];
    ULONG headerSize = *(const ULONG*)(Buf + 0x14);
    ULONG entryCount = *(const ULONG*)(Buf + 0x18);
    ULONG compBlockCount = *(const ULONG*)(Buf + 0x1C);
    ULONG compBlockSize = *(const ULONG*)(Buf + 0x20);
    ULONG compMethodCount = *(const ULONG*)(Buf + 0x24);
    ULONG compMethodLen = *(const ULONG*)(Buf + 0x28);
    ULONG dirIndexSize = *(const ULONG*)(Buf + 0x30);
    UCHAR containerFlags = Buf[0x50];
    ULONG perfectHashSeedsCount = *(const ULONG*)(Buf + 0x54);
    ULONG withoutPerfectHashCount = *(const ULONG*)(Buf + 0x60);

    ULONGLONG off = headerSize;
    off += (ULONGLONG)entryCount * 12ULL;

    Out->OffsetLengthsStart = off;
    off += (ULONGLONG)entryCount * 10ULL;
    Out->OffsetLengthsEnd = off;

    if (version >= 3) {
        off += (ULONGLONG)perfectHashSeedsCount * 4ULL;
        off += (ULONGLONG)withoutPerfectHashCount * 4ULL;
    }
    off += (ULONGLONG)compBlockCount * (ULONGLONG)compBlockSize;
    off += (ULONGLONG)compMethodCount * (ULONGLONG)compMethodLen;
    if ((containerFlags & 0x04) != 0 && off + 4 <= Size) {
        LONG hashSize = *(const LONG*)(Buf + off);
        off += 4;
        if (hashSize > 0 && hashSize <= 4096) {
            off += (ULONGLONG)hashSize * 2ULL;
        }
        off += (ULONGLONG)compBlockCount * 20ULL;
    }
    off += (ULONGLONG)dirIndexSize;

    Out->ChunkMetasStart = off;
    Out->ChunkMetasEnd = off + (ULONGLONG)entryCount * 33ULL;
    Out->Valid = (Out->ChunkMetasEnd <= Size);
    return Out->Valid;
}

static VOID ReadRegistryParameters(_In_ PUNICODE_STRING RegistryPath) {
    UNICODE_STRING paramSubkey;
    RtlInitUnicodeString(&paramSubkey, L"\\Parameters");

    USHORT fullLen = RegistryPath->Length + paramSubkey.Length + sizeof(WCHAR);
    PWCHAR fullBuf = (PWCHAR)ExAllocatePool2(POOL_FLAG_PAGED, fullLen, SHADOW_POOL_TAG);
    if (!fullBuf) return;

    UNICODE_STRING fullPath = { 0, fullLen, fullBuf };
    RtlCopyUnicodeString(&fullPath, RegistryPath);
    RtlAppendUnicodeStringToString(&fullPath, &paramSubkey);

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &fullPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE hKey = NULL;
    if (NT_SUCCESS(ZwOpenKey(&hKey, KEY_READ, &oa))) {
        UCHAR infoBuf[1200];
        ULONG resultLen = 0;

        UNICODE_STRING valName;
        RtlInitUnicodeString(&valName, L"TargetUtoc");
        if (NT_SUCCESS(ZwQueryValueKey(hKey, &valName, KeyValuePartialInformation, infoBuf, sizeof(infoBuf), &resultLen))) {
            PKEY_VALUE_PARTIAL_INFORMATION kv = (PKEY_VALUE_PARTIAL_INFORMATION)infoBuf;
            if (kv->Type == REG_SZ && kv->DataLength < sizeof(g_TargetUtoc)) {
                RtlZeroMemory(g_TargetUtoc, sizeof(g_TargetUtoc));
                RtlCopyMemory(g_TargetUtoc, kv->Data, kv->DataLength);
            }
        }

        RtlInitUnicodeString(&valName, L"ShadowUtocPath");
        if (NT_SUCCESS(ZwQueryValueKey(hKey, &valName, KeyValuePartialInformation, infoBuf, sizeof(infoBuf), &resultLen))) {
            PKEY_VALUE_PARTIAL_INFORMATION kv = (PKEY_VALUE_PARTIAL_INFORMATION)infoBuf;
            if (kv->Type == REG_SZ && kv->DataLength < sizeof(g_ShadowUtocPath)) {
                RtlZeroMemory(g_ShadowUtocPath, sizeof(g_ShadowUtocPath));
                RtlCopyMemory(g_ShadowUtocPath, kv->Data, kv->DataLength);
            }
        }

        RtlInitUnicodeString(&valName, L"RedirectAfterOpen");
        if (NT_SUCCESS(ZwQueryValueKey(hKey, &valName, KeyValuePartialInformation, infoBuf, sizeof(infoBuf), &resultLen))) {
            PKEY_VALUE_PARTIAL_INFORMATION kv = (PKEY_VALUE_PARTIAL_INFORMATION)infoBuf;
            if (kv->Type == REG_DWORD && kv->DataLength == sizeof(ULONG)) {
                g_RedirectAfterOpen = *(ULONG*)kv->Data;
            }
        }

        ZwClose(hKey);
    }

    ExFreePoolWithTag(fullBuf, SHADOW_POOL_TAG);
}

static NTSTATUS LoadShadowUtocFile(VOID) {
    if (g_ShadowUtocPath[0] == L'\0') return STATUS_OBJECT_NAME_NOT_FOUND;

    UNICODE_STRING pathStr;
    RtlInitUnicodeString(&pathStr, g_ShadowUtocPath);

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &pathStr, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE hFile = NULL;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status = ZwCreateFile(
        &hFile,
        GENERIC_READ | SYNCHRONIZE,
        &oa,
        &iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
        NULL,
        0
    );
    if (!NT_SUCCESS(status)) return status;

    FILE_STANDARD_INFORMATION fsi;
    status = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(status) || fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > (256LL * 1024 * 1024)) {
        ZwClose(hFile);
        return STATUS_INVALID_FILE_FOR_SECTION;
    }

    SIZE_T sz = (SIZE_T)fsi.EndOfFile.QuadPart;
    PUCHAR buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, sz, SHADOW_POOL_TAG);
    if (!buf) {
        ZwClose(hFile);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    LARGE_INTEGER offset = { 0 };
    status = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, buf, (ULONG)sz, &offset, NULL);
    ZwClose(hFile);

    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(buf, SHADOW_POOL_TAG);
        return status;
    }

    UTOC_LAYOUT layout;
    if (!ParseUtocLayout(buf, sz, &layout)) {
        ExFreePoolWithTag(buf, SHADOW_POOL_TAG);
        return STATUS_DATA_ERROR;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&g_StateLock, &oldIrql);
    if (g_ShadowBuffer) {
        ExFreePoolWithTag(g_ShadowBuffer, SHADOW_POOL_TAG);
    }
    g_ShadowBuffer = buf;
    g_ShadowSize = sz;
    g_Layout = layout;
    KeReleaseSpinLock(&g_StateLock, oldIrql);

    return STATUS_SUCCESS;
}

VOID CleanupStreamHandleContext(_In_ PFLT_CONTEXT Context, _In_ FLT_CONTEXT_TYPE ContextType) {
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(ContextType);
}

FLT_PREOP_CALLBACK_STATUS PreCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
) {
    UNREFERENCED_PARAMETER(FltObjects);
    *CompletionContext = NULL;

    if (FlagOn(Data->Iopb->OperationFlags, SL_OPEN_PAGING_FILE)) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    PFLT_FILE_NAME_INFORMATION nameInfo = NULL;
    if (!NT_SUCCESS(FltGetFileNameInformation(Data, FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_DEFAULT, &nameInfo))) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    BOOLEAN match = EndsWithInsensitiveUnicode(&nameInfo->Name, g_TargetUtoc);
    FltReleaseFileNameInformation(nameInfo);

    return match ? FLT_PREOP_SUCCESS_WITH_CALLBACK : FLT_PREOP_SUCCESS_NO_CALLBACK;
}

FLT_POSTOP_CALLBACK_STATUS PostCreate(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_opt_ PVOID CompletionContext,
    _In_ FLT_POST_OPERATION_FLAGS Flags
) {
    UNREFERENCED_PARAMETER(CompletionContext);
    if (FlagOn(Flags, FLTFL_POST_OPERATION_DRAINING) || !NT_SUCCESS(Data->IoStatus.Status)) {
        return FLT_POSTOP_FINISHED_PROCESSING;
    }

    if (g_ShadowBuffer == NULL) {
        LoadShadowUtocFile();
    }

    PSHADOW_STREAM_CTX ctx = NULL;
    NTSTATUS status = FltAllocateContext(g_FilterHandle, FLT_STREAMHANDLE_CONTEXT, sizeof(SHADOW_STREAM_CTX), NonPagedPoolNx, (PFLT_CONTEXT*)&ctx);
    if (!NT_SUCCESS(status)) {
        return FLT_POSTOP_FINISHED_PROCESSING;
    }

    LONG seq = InterlockedIncrement(&g_OpenCounter);
    ctx->OpenSeq = (ULONG)seq;
    ctx->RedirectActive = ((ULONG)seq > g_RedirectAfterOpen) && (g_ShadowBuffer != NULL) && g_Layout.Valid;

    status = FltSetStreamHandleContext(FltObjects->Instance, FltObjects->FileObject, FLT_SET_CONTEXT_REPLACE_IF_EXISTS, ctx, NULL);
    FltReleaseContext(ctx);
    UNREFERENCED_PARAMETER(status);

    return FLT_POSTOP_FINISHED_PROCESSING;
}

FLT_PREOP_CALLBACK_STATUS PreRead(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID* CompletionContext
) {
    *CompletionContext = NULL;

    PSHADOW_STREAM_CTX ctx = NULL;
    if (!NT_SUCCESS(FltGetStreamHandleContext(FltObjects->Instance, FltObjects->FileObject, (PFLT_CONTEXT*)&ctx))) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    if (!ctx->RedirectActive) {
        FltReleaseContext(ctx);
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    // Lock user buffer thanh MDL de PostRead truy cap an toan o moi IRQL
    if (Data->Iopb->Parameters.Read.MdlAddress == NULL && !FlagOn(Data->Flags, FLTFL_CALLBACK_DATA_SYSTEM_BUFFER)) {
        if (!NT_SUCCESS(FltLockUserBuffer(Data))) {
            FltReleaseContext(ctx);
            return FLT_PREOP_SUCCESS_NO_CALLBACK;
        }
    }

    *CompletionContext = ctx;
    return FLT_PREOP_SUCCESS_WITH_CALLBACK;
}

FLT_POSTOP_CALLBACK_STATUS PostRead(
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _In_opt_ PVOID CompletionContext,
    _In_ FLT_POST_OPERATION_FLAGS Flags
) {
    UNREFERENCED_PARAMETER(FltObjects);
    PSHADOW_STREAM_CTX ctx = (PSHADOW_STREAM_CTX)CompletionContext;

    if (FlagOn(Flags, FLTFL_POST_OPERATION_DRAINING) || !NT_SUCCESS(Data->IoStatus.Status) || Data->IoStatus.Information == 0) {
        if (ctx) FltReleaseContext(ctx);
        return FLT_POSTOP_FINISHED_PROCESSING;
    }

    PUCHAR dstBuf = NULL;
    if (Data->Iopb->Parameters.Read.MdlAddress != NULL) {
        dstBuf = (PUCHAR)MmGetSystemAddressForMdlSafe(Data->Iopb->Parameters.Read.MdlAddress, NormalPagePriority | MdlMappingNoExecute);
    } else if (FlagOn(Data->Flags, FLTFL_CALLBACK_DATA_SYSTEM_BUFFER)) {
        dstBuf = (PUCHAR)Data->Iopb->Parameters.Read.ReadBuffer;
    }

    if (dstBuf && ctx && ctx->RedirectActive) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&g_StateLock, &oldIrql);

        if (g_ShadowBuffer && g_Layout.Valid) {
            ULONGLONG readStart = (ULONGLONG)Data->Iopb->Parameters.Read.ByteOffset.QuadPart;
            ULONGLONG bytesRead = (ULONGLONG)Data->IoStatus.Information;
            ULONGLONG readEnd = readStart + bytesRead;

            // 1. Ghi de vung OffsetLengths
            ULONGLONG ovStart = (readStart > g_Layout.OffsetLengthsStart) ? readStart : g_Layout.OffsetLengthsStart;
            ULONGLONG ovEnd = (readEnd < g_Layout.OffsetLengthsEnd) ? readEnd : g_Layout.OffsetLengthsEnd;
            if (ovStart < ovEnd && ovEnd <= g_ShadowSize) {
                RtlCopyMemory(dstBuf + (ovStart - readStart), g_ShadowBuffer + ovStart, (SIZE_T)(ovEnd - ovStart));
            }

            // 2. Ghi de vung ChunkMetas
            ovStart = (readStart > g_Layout.ChunkMetasStart) ? readStart : g_Layout.ChunkMetasStart;
            ovEnd = (readEnd < g_Layout.ChunkMetasEnd) ? readEnd : g_Layout.ChunkMetasEnd;
            if (ovStart < ovEnd && ovEnd <= g_ShadowSize) {
                RtlCopyMemory(dstBuf + (ovStart - readStart), g_ShadowBuffer + ovStart, (SIZE_T)(ovEnd - ovStart));
            }
        }

        KeReleaseSpinLock(&g_StateLock, oldIrql);
    }

    if (ctx) FltReleaseContext(ctx);
    return FLT_POSTOP_FINISHED_PROCESSING;
}

static const FLT_OPERATION_REGISTRATION Callbacks[] = {
    { IRP_MJ_CREATE, 0, PreCreate, PostCreate },
    { IRP_MJ_READ,   0, PreRead,   PostRead   },
    { IRP_MJ_OPERATION_END }
};

static const FLT_CONTEXT_REGISTRATION Contexts[] = {
    { FLT_STREAMHANDLE_CONTEXT, 0, CleanupStreamHandleContext, sizeof(SHADOW_STREAM_CTX), SHADOW_POOL_TAG },
    { FLT_CONTEXT_END }
};

static const FLT_REGISTRATION FilterRegistration = {
    sizeof(FLT_REGISTRATION),
    FLT_REGISTRATION_VERSION,
    0,
    Contexts,
    Callbacks,
    ShadowUnload,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL
};

NTSTATUS ShadowUnload(_In_ FLT_FILTER_UNLOAD_FLAGS Flags) {
    UNREFERENCED_PARAMETER(Flags);
    PAGED_CODE();

    FltUnregisterFilter(g_FilterHandle);

    if (g_ShadowBuffer) {
        ExFreePoolWithTag(g_ShadowBuffer, SHADOW_POOL_TAG);
        g_ShadowBuffer = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath) {
    KeInitializeSpinLock(&g_StateLock);
    ReadRegistryParameters(RegistryPath);
    LoadShadowUtocFile();

    NTSTATUS status = FltRegisterFilter(DriverObject, &FilterRegistration, &g_FilterHandle);
    if (NT_SUCCESS(status)) {
        status = FltStartFiltering(g_FilterHandle);
        if (!NT_SUCCESS(status)) {
            FltUnregisterFilter(g_FilterHandle);
        }
    }
    return status;
}
