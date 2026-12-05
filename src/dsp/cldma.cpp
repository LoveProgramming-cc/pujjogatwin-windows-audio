/*++
    dsp/cldma.cpp - cAVS 1.5 Code-Loader DMA (CL-DMA).

    ORIGINAL REFERENCE IMPLEMENTATION, SUPERSEDED (cAVS 1.5 only, not bound or
    validated). Comet Lake and Tiger Lake load firmware over an HD-Audio stream
    (hda_stream.cpp).

    Streams the base firmware from host memory to the DSP boot ROM. Modeled on
    the Linux skl-sst-cldma.c sequence (spec), simplified for a one-shot base-fw
    load: a single physically-contiguous staging buffer sized to the whole blob
    plus a one-entry BDL, so there is no ring-buffer chunking. The caller detects
    completion by polling the FW status register (RFW_START), so CL-DMA interrupts
    are left disabled (we have no ISR).

    All CL_SD registers are on the DSP BAR (PCI BAR4), same base as ADSPCS.
--*/
#include "sst_dsp.h"
#include "cavs_regs.h"

// Buffer descriptor list entry (HD-Audio format): addr lo/hi, length, IOC flag.
typedef struct _CAVS_BDLE {
    ULONG AddrLow;
    ULONG AddrHigh;
    ULONG Length;
    ULONG Ioc;      // bit0 = interrupt on completion
} CAVS_BDLE, *PCAVS_BDLE;

static VOID
CldmaStreamClear(_In_ PCSSST_DSP Dsp)
{
    // Ensure RUN is cleared, drop interrupt enables + stream number, zero BDL/CBL/LVI.
    CsSstDspUpdateBits(Dsp, CAVS_REG_CL_SD_CTL, CAVS_CL_SD_CTL_RUN, 0);
    CsSstDspUpdateBits(Dsp, CAVS_REG_CL_SD_CTL,
        CAVS_CL_SD_CTL_IOCE | CAVS_CL_SD_CTL_FEIE | CAVS_CL_SD_CTL_DEIE |
        CAVS_CL_SD_CTL_STRM(0xF), 0);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SD_BDLPL, 0);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SD_BDLPU, 0);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SD_CBL, 0);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SD_LVI, 0);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstCldmaPrepare(_In_ PCSSST_DSP Dsp, _In_ ULONG DataSize)
{
    PAGED_CODE();

    ULONG bufSize = (ULONG)ROUND_TO_PAGES(DataSize);
    PHYSICAL_ADDRESS high;
    high.QuadPart = -1;   // highest acceptable physical address (all bits set)

    // Contiguous staging buffer (x64 DMA is cache-coherent, so cached is fine).
    PVOID data = MmAllocateContiguousMemory(bufSize, high);
    if (!data) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(data, bufSize);

    // Contiguous BDL (page-aligned => satisfies 128-byte alignment).
    PVOID bdl = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!bdl) {
        MmFreeContiguousMemory(data);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(bdl, PAGE_SIZE);

    Dsp->ClData     = data;
    Dsp->ClDataPa   = MmGetPhysicalAddress(data);
    Dsp->ClDataSize = bufSize;
    Dsp->ClBdl      = bdl;
    Dsp->ClBdlPa    = MmGetPhysicalAddress(bdl);

    // One BDL entry covering the whole staging buffer, IOC set.
    PCAVS_BDLE e = (PCAVS_BDLE)bdl;
    e->AddrLow  = Dsp->ClDataPa.LowPart;
    e->AddrHigh = Dsp->ClDataPa.HighPart;
    e->Length   = bufSize;
    e->Ioc      = 1;

    // Program the CL-DMA stream descriptor.
    CldmaStreamClear(Dsp);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SD_BDLPL, CAVS_BDLPL_ALIGN(Dsp->ClBdlPa.LowPart));
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SD_BDLPU, Dsp->ClBdlPa.HighPart);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SD_CBL, bufSize);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SD_LVI, 0);   // single entry: last valid index 0
    CsSstDspUpdateBits(Dsp, CAVS_REG_CL_SD_CTL,
                       CAVS_CL_SD_CTL_STRM(0xF), CAVS_CL_SD_CTL_STRM(CAVS_CL_STREAM_NUMBER));

    DBGPRINT("cldma prepared: buf=%p pa=0x%llx size=0x%x bdl_pa=0x%llx",
             data, Dsp->ClDataPa.QuadPart, bufSize, Dsp->ClBdlPa.QuadPart);
    return STATUS_SUCCESS;
}

static VOID
CldmaRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable)
{
    CsSstDspUpdateBits(Dsp, CAVS_REG_CL_SD_CTL, CAVS_CL_SD_CTL_RUN,
                       Enable ? CAVS_CL_SD_CTL_RUN : 0);
    // Wait (~900us) for the RUN bit to reflect the request.
    for (int i = 0; i < 300; i++) {
        ULONG run = CsSstDspRead32(Dsp, CAVS_REG_CL_SD_CTL) & CAVS_CL_SD_CTL_RUN;
        if ((Enable && run) || (!Enable && !run)) {
            return;
        }
        KeStallExecutionProcessor(3);
    }
    DBGPRINT("cldma RUN=%d not acknowledged", Enable);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstCldmaTransfer(_In_ PCSSST_DSP Dsp, _In_reads_bytes_(Size) const VOID* FwData, _In_ ULONG Size)
{
    PAGED_CODE();
    if (!Dsp->ClData || Size == 0 || Size > Dsp->ClDataSize) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlCopyMemory(Dsp->ClData, FwData, Size);
    KeMemoryBarrier();   // ensure the staging buffer is visible before DMA starts

    // Software position: tell the DSP how many bytes to pull, then run.
    CsSstDspUpdateBits(Dsp, CAVS_REG_CL_SPBFCCTL, CAVS_CL_SPBFCCTL_SPIBE, CAVS_CL_SPBFCCTL_SPIBE);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SPIB, Size);
    CldmaRun(Dsp, TRUE);

    DBGPRINT("cldma transfer started: %lu bytes", Size);
    return STATUS_SUCCESS;
}

VOID
CsSstCldmaStop(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp->BarBase) {
        return;
    }
    CldmaRun(Dsp, FALSE);
    CsSstDspUpdateBits(Dsp, CAVS_REG_CL_SPBFCCTL, CAVS_CL_SPBFCCTL_SPIBE, 0);
    CsSstDspWrite32(Dsp, CAVS_REG_CL_SPIB, 0);
}

VOID
CsSstCldmaCleanup(_In_ PCSSST_DSP Dsp)
{
    CsSstCldmaStop(Dsp);
    CldmaStreamClear(Dsp);
    if (Dsp->ClData) { MmFreeContiguousMemory(Dsp->ClData); Dsp->ClData = NULL; }
    if (Dsp->ClBdl)  { MmFreeContiguousMemory(Dsp->ClBdl);  Dsp->ClBdl  = NULL; }
    Dsp->ClDataSize = 0;
}
