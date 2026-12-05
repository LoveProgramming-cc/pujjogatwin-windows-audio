/*++
    dsp/fw_load.cpp - read a DSP firmware blob from disk.

    The INF copies the firmware to %12% (\SystemRoot\System32\drivers), so we
    open \SystemRoot\System32\drivers\<name> and read it into a pool buffer.
    PASSIVE_LEVEL only (called from StartDevice).
--*/
#include "sst_dsp.h"
#include <ntstrsafe.h>   // links ntstrsafe.lib

#define CSSST_FW_DIR  L"\\SystemRoot\\System32\\drivers\\"

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstReadFirmware(_In_ PCWSTR FileName, _Outptr_result_bytebuffer_(*Size) PVOID* Data, _Out_ ULONG* Size)
{
    PAGED_CODE();
    *Data = NULL;
    *Size = 0;

    // Build "\SystemRoot\System32\drivers\<FileName>".
    WCHAR path[256];
    NTSTATUS status = RtlStringCchCopyW(path, ARRAYSIZE(path), CSSST_FW_DIR);
    if (NT_SUCCESS(status)) {
        status = RtlStringCchCatW(path, ARRAYSIZE(path), FileName);
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    UNICODE_STRING uPath;
    RtlInitUnicodeString(&uPath, path);

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &uPath,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);

    HANDLE h = NULL;
    IO_STATUS_BLOCK iosb;
    status = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL, 0);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("firmware open failed 0x%08x: %ws", status, path);
        return status;
    }

    FILE_STANDARD_INFORMATION fsi;
    status = ZwQueryInformationFile(h, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(status)) {
        goto done;
    }
    if (fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > (64 * 1024 * 1024)) {
        status = STATUS_FILE_INVALID;   // empty or implausibly large
        goto done;
    }

    {
        ULONG size = (ULONG)fsi.EndOfFile.QuadPart;
        PVOID buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, size, CSSST_POOLTAG);
        if (!buf) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto done;
        }

        LARGE_INTEGER offset;
        offset.QuadPart = 0;
        status = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, size, &offset, NULL);
        if (!NT_SUCCESS(status) || iosb.Information != size) {
            DBGPRINT("firmware read failed 0x%08x (%Iu/%lu)", status, iosb.Information, size);
            ExFreePool(buf);
            if (NT_SUCCESS(status)) { status = STATUS_END_OF_FILE; }
            goto done;
        }

        *Data = buf;
        *Size = size;
        DBGPRINT("firmware loaded: %ws (%lu bytes)", FileName, size);
        status = STATUS_SUCCESS;
    }

done:
    ZwClose(h);
    return status;
}

VOID
CsSstFreeFirmware(_In_opt_ PVOID Data)
{
    if (Data) {
        ExFreePool(Data);
    }
}
