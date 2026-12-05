/*++
    dsp/sof_tplg.cpp - SOF topology (.tplg) reader + block walker.

    Reads the board ALSA topology file (shipped alongside the firmware) and walks
    its typed-block structure to inventory the pipelines/PCMs/DAIs. This is the
    first stage of the topology loader; later stages parse the DAPM-widget vendor
    tokens into SOF components and drive the PIPE_NEW/COMP_NEW/CONNECT IPC flow.

    Format: ALSA topology UAPI (snd_soc_tplg_hdr) as a specification.
--*/
#include "sof_tplg.h"

// Little-endian u32 read from a byte buffer (bounds checked by callers).
static __forceinline ULONG TRd32(_In_ const UCHAR* Buf, _In_ ULONG Off)
{
    ULONG v;
    RtlCopyMemory(&v, Buf + Off, sizeof(v));
    return v;
}

// snd_soc_tplg_hdr: magic@0, abi@4, version@8, type@12, size@16, vendor_type@20,
// payload_size@24, index@28, count@32  (36 bytes).
#define TPLG_HDR_SIZE 36

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofTplgParse(_In_ PCSSST_DSP Dsp, _In_ PCWSTR FileName)
{
    PAGED_CODE();

    Dsp->TplgStatus   = (ULONG)STATUS_UNSUCCESSFUL;
    Dsp->TplgSize     = 0;
    Dsp->TplgWidgets  = 0;
    Dsp->TplgPcms     = 0;
    Dsp->TplgDaiLinks = 0;
    Dsp->TplgGraphs   = 0;

    PVOID buf = NULL;
    ULONG size = 0;
    NTSTATUS status = CsSstReadFirmware(FileName, &buf, &size);
    if (!NT_SUCCESS(status)) {
        Dsp->TplgStatus = (ULONG)status;
        DBGPRINT("sof-tplg: read %ws failed 0x%08x", FileName, status);
        return status;
    }
    Dsp->TplgSize = size;

    const UCHAR* b = (const UCHAR*)buf;
    ULONG off = 0;
    ULONG blocks = 0;
    status = STATUS_SUCCESS;

    while (off + TPLG_HDR_SIZE <= size && blocks < 256) {
        if (TRd32(b, off) != SND_SOC_TPLG_MAGIC) {
            DBGPRINT("sof-tplg: bad magic at 0x%x", off);
            status = STATUS_INVALID_IMAGE_FORMAT;
            break;
        }
        ULONG type    = TRd32(b, off + 12);
        ULONG hdrSize = TRd32(b, off + 16);
        ULONG payload = TRd32(b, off + 24);
        ULONG count   = TRd32(b, off + 32);

        if (hdrSize < TPLG_HDR_SIZE || (ULONGLONG)off + hdrSize + payload > size) {
            DBGPRINT("sof-tplg: truncated block at 0x%x (hdr=%u pay=%u)", off, hdrSize, payload);
            status = STATUS_INVALID_IMAGE_FORMAT;
            break;
        }

        switch (type) {
        case SND_SOC_TPLG_TYPE_DAPM_WIDGET:  Dsp->TplgWidgets  += count; break;
        case SND_SOC_TPLG_TYPE_PCM:          Dsp->TplgPcms     += count; break;
        case SND_SOC_TPLG_TYPE_BACKEND_LINK: Dsp->TplgDaiLinks += count; break;
        case SND_SOC_TPLG_TYPE_DAI_LINK:     Dsp->TplgDaiLinks += count; break;
        case SND_SOC_TPLG_TYPE_DAPM_GRAPH:   Dsp->TplgGraphs   += count; break;
        default: break;
        }

        off += hdrSize + payload;
        blocks++;
    }

    Dsp->TplgStatus = (ULONG)status;
    DBGPRINT("sof-tplg: %ws size=%u blocks=%u widgets=%u pcms=%u dais=%u graphs=%u status=0x%08x",
             FileName, size, blocks, Dsp->TplgWidgets, Dsp->TplgPcms,
             Dsp->TplgDaiLinks, Dsp->TplgGraphs, status);

    CsSstFreeFirmware(buf);
    return status;
}
