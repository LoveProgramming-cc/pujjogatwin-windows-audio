/*++
    dsp/hda_stream.cpp - cAVS 1.8 base-firmware code loader over an HD-Audio
    output DMA stream (PCI BAR0).

    On cAVS 1.8 (Comet Lake / CNL) the boot ROM pulls the base firmware from a
    real HD-Audio output DMA stream rather than the dedicated DSP-BAR CL-DMA used
    on cAVS 1.5. This file brings the HDA controller out of reset, discovers the
    stream layout (GCAP) and the SPB (software-position) capability, and programs
    one output stream descriptor for a one-shot firmware transfer.

    Modeled on the Linux HD-Audio core (sound/hda/hdac_stream.c,
    sound/hda/hdac_controller.c) and the skylake/avs DSP loader as a register
    *specification*; no GPL code is copied. Register map: dsp/hda_regs.h.

    All register access is on BAR0 (CsSstHda* accessors), distinct from the DSP
    BAR (BAR4) used elsewhere. Runs at PASSIVE_LEVEL; completion is detected by
    the caller polling the DSP FW status register, so stream interrupts stay off.
--*/
#include "sst_dsp.h"
#include "hda_regs.h"

// HD-Audio buffer descriptor list entry: addr lo/hi, length, IOC flag.
typedef struct _HDA_BDLE {
    ULONG AddrLow;
    ULONG AddrHigh;
    ULONG Length;
    ULONG Ioc;      // bit0 = interrupt on completion
} HDA_BDLE, *PHDA_BDLE;

//============================================================================
// Controller bring-up: exit link reset, cache GCAP, find the SPB capability.
//============================================================================
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaControllerInit(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();

    if (!Dsp->HdaBarBase) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    // Standard azx link reset: enter reset (CRST=0), then exit (CRST=1). This
    // leaves the controller's stream DMA engines in a known, usable state.
    CsSstHdaUpdateBits32(Dsp, HDA_REG_GCTL, HDA_GCTL_RESET, 0);
    for (ULONG i = 0; (CsSstHdaRead32(Dsp, HDA_REG_GCTL) & HDA_GCTL_RESET) != 0; i++) {
        if (i >= 1000) { DBGPRINT("hda: enter-reset timeout"); return STATUS_IO_TIMEOUT; }
        KeStallExecutionProcessor(10);
    }
    KeStallExecutionProcessor(20);

    CsSstHdaUpdateBits32(Dsp, HDA_REG_GCTL, HDA_GCTL_RESET, HDA_GCTL_RESET);
    for (ULONG i = 0; (CsSstHdaRead32(Dsp, HDA_REG_GCTL) & HDA_GCTL_RESET) == 0; i++) {
        if (i >= 1000) { DBGPRINT("hda: exit-reset timeout"); return STATUS_IO_TIMEOUT; }
        KeStallExecutionProcessor(10);
    }
    // Codecs/links need ~521us to settle after reset exit.
    KeStallExecutionProcessor(600);

    Dsp->HdaGcap = CsSstHdaRead16(Dsp, HDA_REG_GCAP);
    ULONG iss = HDA_GCAP_ISS(Dsp->HdaGcap);
    ULONG oss = HDA_GCAP_OSS(Dsp->HdaGcap);

    // Use the first output stream descriptor. Output descriptors follow the input
    // ones; its HD-Audio stream tag is 1 (first output-direction stream).
    Dsp->HdaStreamIndex = iss;
    Dsp->HdaStreamTag   = 1;
    Dsp->HdaStreamBase  = HDA_SD_BASE + Dsp->HdaStreamIndex * HDA_SD_INTERVAL;

    // Capture (DMIC) uses the first INPUT stream descriptor (global index 0). On cAVS the
    // firmware host DMA maps stream_tag to the SD index WITHIN its direction (offset =
    // tag-1), so the tag MUST match the SD: input SD 0 => tag 1 (not 2). A mismatched tag
    // made the firmware target a different input SD, so no data reached our buffer. Input
    // and output tags are independent (output tag 1 = output SD iss+0), so tag 1 is fine.
    Dsp->HdaCapStreamIndex = 0;
    Dsp->HdaCapStreamTag   = 1;   // = HdaCapStreamIndex + 1
    Dsp->HdaCapStreamBase  = HDA_SD_BASE + Dsp->HdaCapStreamIndex * HDA_SD_INTERVAL;

    // Walk the extended-capability linked list for the SPB (software position)
    // and PP (processing pipe) capabilities. SPB bounds the code-load DMA to the
    // firmware size; PP routes the host output stream to the DSP.
    Dsp->HdaSpbBase = 0;
    Dsp->HdaPpBase  = 0;
    Dsp->HdaMlBase  = 0;
    ULONG off = CsSstHdaRead32(Dsp, HDA_REG_LLCH) & 0xFFFF;
    for (ULONG guard = 0; off != 0 && off < Dsp->HdaBarLength && guard < 32; guard++) {
        ULONG hdr = CsSstHdaRead32(Dsp, off);
        switch (HDA_CAP_HDR_ID(hdr)) {
        case HDA_SPB_CAP_ID: Dsp->HdaSpbBase = off; break;
        case HDA_PP_CAP_ID:  Dsp->HdaPpBase  = off; break;
        case HDA_ML_CAP_ID:  Dsp->HdaMlBase  = off; break;
        }
        ULONG next = HDA_CAP_HDR_NEXT(hdr);
        if (next == off) { break; }   // malformed list guard
        off = next;
    }

    // Enable global processing so host streams can be routed to the DSP pipe.
    if (Dsp->HdaPpBase) {
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL,
                             HDA_PP_PPCTL_GPROCEN, HDA_PP_PPCTL_GPROCEN);
    }

    DBGPRINT("hda controller ready: GCAP=0x%04x iss=%lu oss=%lu -> sd#%lu base=0x%x tag=%lu spb=0x%x pp=0x%x",
             Dsp->HdaGcap, iss, oss, Dsp->HdaStreamIndex, Dsp->HdaStreamBase,
             Dsp->HdaStreamTag, Dsp->HdaSpbBase, Dsp->HdaPpBase);

    if (oss == 0) {
        DBGPRINT("hda: no output streams reported");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Dsp->HdaPpBase == 0) {
        DBGPRINT("hda: no PP capability - cannot route stream to DSP");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

//============================================================================
// Output stream descriptor helpers (offsets relative to the SD block on BAR0).
//============================================================================
static __forceinline ULONG SdReg(_In_ PCSSST_DSP Dsp, _In_ ULONG RegOffset)
{
    return Dsp->HdaStreamBase + RegOffset;
}

// Stop the stream and clear its descriptor to a known state.
static VOID
HdaStreamClear(_In_ PCSSST_DSP Dsp)
{
    // Clear RUN (and the low control byte: SRST/RUN/IOCE), ack status bits.
    CsSstHdaWrite8(Dsp, SdReg(Dsp, HDA_SD_CTL), 0);
    CsSstHdaWrite8(Dsp, SdReg(Dsp, HDA_SD_STS), HDA_SD_STS_ACK);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_BDLPL), 0);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_BDLPU), 0);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_CBL), 0);
    CsSstHdaWrite16(Dsp, SdReg(Dsp, HDA_SD_LVI), 0);
}

// Reset the stream descriptor (SRST pulse), per the HD-Audio spec.
static VOID
HdaStreamReset(_In_ PCSSST_DSP Dsp)
{
    HdaStreamClear(Dsp);

    // Enter reset: set SRST, wait until it reads back set.
    CsSstHdaWrite8(Dsp, SdReg(Dsp, HDA_SD_CTL), HDA_SD_CTL_SRST);
    for (ULONG i = 0; i < 1000; i++) {
        if (CsSstHdaRead8(Dsp, SdReg(Dsp, HDA_SD_CTL)) & HDA_SD_CTL_SRST) { break; }
        KeStallExecutionProcessor(3);
    }
    // Exit reset: clear SRST, wait until it reads back clear.
    CsSstHdaWrite8(Dsp, SdReg(Dsp, HDA_SD_CTL), 0);
    for (ULONG i = 0; i < 1000; i++) {
        if ((CsSstHdaRead8(Dsp, SdReg(Dsp, HDA_SD_CTL)) & HDA_SD_CTL_SRST) == 0) { break; }
        KeStallExecutionProcessor(3);
    }
}

//============================================================================
// Code-loader prepare / copy / run / cleanup.
//============================================================================
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaCodeLoaderPrepare(_In_ PCSSST_DSP Dsp, _In_ ULONG DataSize)
{
    PAGED_CODE();

    ULONG bufSize = (ULONG)ROUND_TO_PAGES(DataSize);
    // Keep the code-load DMA buffer below 4 GB: not every HDA controller advertises
    // 64-bit addressing (GCAP bit 0), and the blob is small.
    PHYSICAL_ADDRESS high;
    high.QuadPart = 0xFFFFFFFF;

    PVOID data = MmAllocateContiguousMemory(bufSize, high);
    if (!data) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(data, bufSize);

    PVOID bdl = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!bdl) {
        MmFreeContiguousMemory(data);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(bdl, PAGE_SIZE);

    Dsp->HdaFwBuf     = data;
    Dsp->HdaFwBufPa   = MmGetPhysicalAddress(data);
    Dsp->HdaFwBufSize = bufSize;
    Dsp->HdaBdl       = bdl;
    Dsp->HdaBdlPa     = MmGetPhysicalAddress(bdl);

    // Single BDL entry covering the whole buffer, IOC set.
    PHDA_BDLE e = (PHDA_BDLE)bdl;
    e->AddrLow  = Dsp->HdaFwBufPa.LowPart;
    e->AddrHigh = Dsp->HdaFwBufPa.HighPart;
    e->Length   = bufSize;
    e->Ioc      = 1;

    // Program the output stream descriptor (stopped).
    HdaStreamReset(Dsp);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_BDLPL), HDA_BDLPL_ALIGN(Dsp->HdaBdlPa.LowPart));
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_BDLPU), Dsp->HdaBdlPa.HighPart);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_CBL), bufSize);
    CsSstHdaWrite16(Dsp, SdReg(Dsp, HDA_SD_LVI), 0);          // single entry
    CsSstHdaWrite16(Dsp, SdReg(Dsp, HDA_SD_FORMAT), HDA_CL_STREAM_FORMAT);

    // Stream tag into SD_CTL bits 20..23 (preserving the rest).
    CsSstHdaUpdateBits32(Dsp, SdReg(Dsp, HDA_SD_CTL),
                         HDA_SD_CTL_STREAM_MASK, HDA_SD_CTL_STREAM(Dsp->HdaStreamTag));

    // Route this host output stream to the DSP processing pipe (decouple from the
    // external HD-Audio link) so the firmware DMA reaches the DSP, not a codec.
    if (Dsp->HdaPpBase) {
        ULONG pmask = HDA_PP_PPCTL_PROCEN(Dsp->HdaStreamIndex);
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL, pmask, pmask);
    }

    // Bound the DMA to exactly the firmware size via SPB, if the capability is
    // present (matches the Linux AVS loader).
    if (Dsp->HdaSpbBase) {
        ULONG mask = (1u << Dsp->HdaStreamIndex);
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaSpbBase + HDA_SPB_SPBFCCTL, mask, mask);
        CsSstHdaWrite32(Dsp,
            Dsp->HdaSpbBase + HDA_SPB_REGBASE + Dsp->HdaStreamIndex * HDA_SPB_INTERVAL + HDA_SPB_SPIB,
            DataSize);
    }

    DBGPRINT("hda code-loader prepared: buf=%p pa=0x%llx bufsz=0x%x fwsz=0x%x bdl_pa=0x%llx sd=0x%x tag=%lu",
             data, Dsp->HdaFwBufPa.QuadPart, bufSize, DataSize, Dsp->HdaBdlPa.QuadPart,
             Dsp->HdaStreamBase, Dsp->HdaStreamTag);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaCodeLoaderCopy(_In_ PCSSST_DSP Dsp, _In_reads_bytes_(Size) const VOID* FwData, _In_ ULONG Size)
{
    PAGED_CODE();
    if (!Dsp->HdaFwBuf || Size == 0 || Size > Dsp->HdaFwBufSize) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlCopyMemory(Dsp->HdaFwBuf, FwData, Size);
    KeMemoryBarrier();   // buffer must be visible before the DMA engine starts
    return STATUS_SUCCESS;
}

VOID
CsSstHdaCodeLoaderRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable)
{
    if (!Dsp->HdaBarBase) {
        return;
    }
    // Set/clear RUN in the low control byte (preserve SRST/IOCE state = 0).
    UCHAR ctl = CsSstHdaRead8(Dsp, SdReg(Dsp, HDA_SD_CTL));
    if (Enable) {
        ctl |= (UCHAR)HDA_SD_CTL_RUN;
    } else {
        ctl &= (UCHAR)~HDA_SD_CTL_RUN;
    }
    CsSstHdaWrite8(Dsp, SdReg(Dsp, HDA_SD_CTL), ctl);

    // Wait (~900us) for RUN to reflect the request.
    for (int i = 0; i < 300; i++) {
        UCHAR run = CsSstHdaRead8(Dsp, SdReg(Dsp, HDA_SD_CTL)) & HDA_SD_CTL_RUN;
        if ((Enable && run) || (!Enable && !run)) {
            return;
        }
        KeStallExecutionProcessor(3);
    }
    DBGPRINT("hda stream RUN=%d not acknowledged", Enable);
}

// A small integer sine table (one period, 16 samples, Q15) for a test tone.
static const SHORT g_SineQ15[16] = {
    0, 12539, 23170, 30273, 32767, 30273, 23170, 12539,
    0, -12539, -23170, -30273, -32767, -30273, -23170, -12539
};

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaAudioPrepare(_In_ PCSSST_DSP Dsp, _In_ ULONG PeriodBytes, _In_ ULONG NumPeriods)
{
    PAGED_CODE();
    if (!Dsp->HdaBarBase || NumPeriods == 0 || NumPeriods > 32) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG total = PeriodBytes * NumPeriods;
    ULONG bufSize = (ULONG)ROUND_TO_PAGES(total);
    PHYSICAL_ADDRESS high; high.QuadPart = 0xFFFFFFFF;

    PVOID data = MmAllocateContiguousMemory(bufSize, high);
    if (!data) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(data, bufSize);

    PVOID bdl = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!bdl) { MmFreeContiguousMemory(data); return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(bdl, PAGE_SIZE);

    // Fill with a ~1.5 kHz stereo test tone (16-bit interleaved L/R @ 48 kHz):
    // 16-sample sine period => 48000/16 = 3 kHz; step by 2 for ~1.5 kHz feel.
    SHORT* s = (SHORT*)data;
    ULONG frames = total / 4;                  // 4 bytes/frame (2ch x 16-bit)
    for (ULONG i = 0; i < frames; i++) {
        SHORT v = g_SineQ15[i & 0xF];
        s[i * 2 + 0] = v;                      // L
        s[i * 2 + 1] = v;                      // R
    }

    Dsp->HdaFwBuf     = data;
    Dsp->HdaFwBufPa   = MmGetPhysicalAddress(data);
    Dsp->HdaFwBufSize = bufSize;
    Dsp->HdaBdl       = bdl;
    Dsp->HdaBdlPa     = MmGetPhysicalAddress(bdl);

    // Cyclic BDL: one entry per period, IOC on each.
    PHDA_BDLE e = (PHDA_BDLE)bdl;
    for (ULONG i = 0; i < NumPeriods; i++) {
        PHYSICAL_ADDRESS pa = Dsp->HdaFwBufPa; pa.QuadPart += (ULONGLONG)i * PeriodBytes;
        e[i].AddrLow  = pa.LowPart;
        e[i].AddrHigh = pa.HighPart;
        e[i].Length   = PeriodBytes;
        e[i].Ioc      = 1;
    }

    // Program the output stream descriptor (reuse the stream from controller init).
    HdaStreamReset(Dsp);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_BDLPL), HDA_BDLPL_ALIGN(Dsp->HdaBdlPa.LowPart));
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_BDLPU), Dsp->HdaBdlPa.HighPart);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_CBL), PeriodBytes * NumPeriods);
    CsSstHdaWrite16(Dsp, SdReg(Dsp, HDA_SD_LVI), (USHORT)(NumPeriods - 1));
    CsSstHdaWrite16(Dsp, SdReg(Dsp, HDA_SD_FORMAT), 0x0011);   // 48kHz 16-bit 2ch
    CsSstHdaUpdateBits32(Dsp, SdReg(Dsp, HDA_SD_CTL),
                         HDA_SD_CTL_STREAM_MASK, HDA_SD_CTL_STREAM(Dsp->HdaStreamTag));

    // Route this host stream to the DSP processing pipe.
    if (Dsp->HdaPpBase) {
        ULONG pmask = HDA_PP_PPCTL_PROCEN(Dsp->HdaStreamIndex);
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL, pmask, pmask);
    }

    DBGPRINT("hda audio prepared: buf_pa=0x%llx total=0x%x periods=%lu/%lu sd=0x%x tag=%lu",
             Dsp->HdaFwBufPa.QuadPart, PeriodBytes * NumPeriods, NumPeriods, PeriodBytes,
             Dsp->HdaStreamBase, Dsp->HdaStreamTag);
    return STATUS_SUCCESS;
}

VOID
CsSstHdaAudioRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable)
{
    CsSstHdaCodeLoaderRun(Dsp, Enable);   // same SD_CTL RUN control
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaAudioPrepareMdl(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                        _In_ ULONG PeriodBytes, _In_ USHORT SdFormat)
{
    PAGED_CODE();
    if (!Dsp->HdaBarBase || !Mdl || BufBytes == 0 || PeriodBytes == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (MmGetMdlByteOffset(Mdl) != 0 || BufBytes > MmGetMdlByteCount(Mdl)) {
        return STATUS_INVALID_PARAMETER;
    }
    ULONG numPages = 1 + (BufBytes - 1) / PAGE_SIZE;
    if (numPages == 0 || numPages > (PAGE_SIZE / sizeof(HDA_BDLE))) {
        return STATUS_INVALID_PARAMETER;   // BDL must fit in one page
    }

    PPFN_NUMBER pfn = MmGetMdlPfnArray(Mdl);
    for (ULONG i = 0; i < numPages; ++i) {
        if (pfn[i] > 0xFFFFF) { return STATUS_INVALID_PARAMETER; }
    }

    // The data buffer is the WaveRT MDL's pages (owned by the miniport); allocate
    // only the BDL here.
    PHYSICAL_ADDRESS high; high.QuadPart = 0xFFFFFFFF;
    PVOID bdl = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!bdl) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(bdl, PAGE_SIZE);

    Dsp->HdaFwBuf     = NULL;             // not ours to free
    Dsp->HdaFwBufSize = 0;
    Dsp->HdaBdl       = bdl;
    Dsp->HdaBdlPa     = MmGetPhysicalAddress(bdl);

    // One BDL entry per page of the WaveRT buffer; IOC on each period boundary.
    PHDA_BDLE e = (PHDA_BDLE)bdl;
    ULONG off = 0;
    for (ULONG i = 0; i < numPages; i++) {
        PHYSICAL_ADDRESS pa; pa.QuadPart = ((ULONGLONG)pfn[i]) << PAGE_SHIFT;
        ULONG len = PAGE_SIZE;
        if (off + len > BufBytes) { len = BufBytes - off; }
        e[i].AddrLow  = pa.LowPart;
        e[i].AddrHigh = pa.HighPart;
        e[i].Length   = len;
        off += len;
        e[i].Ioc = ((off % PeriodBytes) == 0 || off == BufBytes) ? 1 : 0;
    }

    // Build the SOF host-buffer "page table" the firmware needs: it is NOT the HDA
    // BDL - SOF reads buffer.phy_addr (passed in PCM_PARAMS) as a packed table of
    // 20-bit page frame numbers (2.5 bytes/page: idx=(5*i)>>1; even page writes pfn
    // as LE32, odd page merges (pfn<<4) with the low nibble already there) to set up
    // its host DMA gateway. Without it the gateway reads garbage and the host copier
    // never advances (host_posn stays 0). Format: sound/soc/sof/sof-utils.c
    // snd_sof_create_page_table. The buffer must be <4GB (20-bit PFN).
    {
        ULONG ptBytes = (5 * numPages + 1) / 2;      // ceil(numPages * 2.5)
        if (ptBytes > PAGE_SIZE) { MmFreeContiguousMemory(bdl); Dsp->HdaBdl = NULL; return STATUS_INVALID_PARAMETER; }
        PVOID pt = MmAllocateContiguousMemory(PAGE_SIZE, high);   // high = <4GB
        if (!pt) { MmFreeContiguousMemory(bdl); Dsp->HdaBdl = NULL; return STATUS_INSUFFICIENT_RESOURCES; }
        RtlZeroMemory(pt, PAGE_SIZE);
        PUCHAR tbl = (PUCHAR)pt;
        for (ULONG i = 0; i < numPages; i++) {
            ULONG p   = (ULONG)pfn[i];
            ULONG idx = (5 * i) >> 1;
            ULONG* slot = (ULONG*)(tbl + idx);
            if (i & 1) { *slot = ((*slot) & 0xF) | (p << 4); }
            else       { *slot = p; }
        }
        Dsp->HdaPageTable   = pt;
        Dsp->HdaPageTablePa = MmGetPhysicalAddress(pt);
        Dsp->HdaPageCount   = numPages;
    }

    HdaStreamReset(Dsp);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_BDLPL), HDA_BDLPL_ALIGN(Dsp->HdaBdlPa.LowPart));
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_BDLPU), Dsp->HdaBdlPa.HighPart);
    CsSstHdaWrite32(Dsp, SdReg(Dsp, HDA_SD_CBL), BufBytes);
    CsSstHdaWrite16(Dsp, SdReg(Dsp, HDA_SD_LVI), (USHORT)(numPages - 1));
    CsSstHdaWrite16(Dsp, SdReg(Dsp, HDA_SD_FORMAT), SdFormat);
    CsSstHdaUpdateBits32(Dsp, SdReg(Dsp, HDA_SD_CTL),
                         HDA_SD_CTL_STREAM_MASK, HDA_SD_CTL_STREAM(Dsp->HdaStreamTag));
    if (Dsp->HdaPpBase) {
        ULONG pmask = HDA_PP_PPCTL_PROCEN(Dsp->HdaStreamIndex);
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL, pmask, pmask);
    }

    DBGPRINT("hda audio(mdl) prepared: pages=%lu buf=0x%x period=0x%x sd=0x%x fmt=0x%04x tag=%lu",
             numPages, BufBytes, PeriodBytes, Dsp->HdaStreamBase, SdFormat, Dsp->HdaStreamTag);
    return STATUS_SUCCESS;
}

VOID
CsSstHdaCaptureDiag(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp->HdaBarBase || Dsp->HdaStreamBase == 0) {
        return;
    }
    Dsp->DiagSdLpib   = CsSstHdaRead32(Dsp, SdReg(Dsp, HDA_SD_LPIB));
    Dsp->DiagSdCtlSts = CsSstHdaRead32(Dsp, SdReg(Dsp, HDA_SD_CTL));
}

VOID
CsSstHdaCodeLoaderCleanup(_In_ PCSSST_DSP Dsp)
{
    if (Dsp->HdaBarBase) {
        CsSstHdaCodeLoaderRun(Dsp, FALSE);
        if (Dsp->HdaSpbBase) {
            ULONG mask = (1u << Dsp->HdaStreamIndex);
            CsSstHdaUpdateBits32(Dsp, Dsp->HdaSpbBase + HDA_SPB_SPBFCCTL, mask, 0);
            CsSstHdaWrite32(Dsp,
                Dsp->HdaSpbBase + HDA_SPB_REGBASE + Dsp->HdaStreamIndex * HDA_SPB_INTERVAL + HDA_SPB_SPIB,
                0);
        }
        if (Dsp->HdaPpBase) {
            CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL,
                                 HDA_PP_PPCTL_PROCEN(Dsp->HdaStreamIndex), 0);
        }
        HdaStreamClear(Dsp);
    }
    if (Dsp->HdaFwBuf) { MmFreeContiguousMemory(Dsp->HdaFwBuf); Dsp->HdaFwBuf = NULL; }
    if (Dsp->HdaBdl)   { MmFreeContiguousMemory(Dsp->HdaBdl);   Dsp->HdaBdl   = NULL; }
    if (Dsp->HdaPageTable) { MmFreeContiguousMemory(Dsp->HdaPageTable); Dsp->HdaPageTable = NULL; }
    Dsp->HdaPageCount = 0;
    Dsp->HdaFwBufSize = 0;
}

//============================================================================
// DMIC capture: a dedicated HDA INPUT stream over the WaveRT capture buffer MDL.
// Mirrors the output CsSstHdaAudioPrepareMdl but on Dsp->HdaCap* / the input SD,
// so playback (output SD) and capture (input SD) run independently.
//============================================================================
static __forceinline ULONG SdRegB(_In_ ULONG Base, _In_ ULONG RegOffset)
{
    return Base + RegOffset;
}

// Reset + clear a stream descriptor at an arbitrary SD base (SRST pulse).
static VOID HdaStreamResetBase(_In_ PCSSST_DSP Dsp, _In_ ULONG Base)
{
    CsSstHdaWrite8(Dsp, SdRegB(Base, HDA_SD_CTL), 0);
    CsSstHdaWrite8(Dsp, SdRegB(Base, HDA_SD_STS), HDA_SD_STS_ACK);
    CsSstHdaWrite32(Dsp, SdRegB(Base, HDA_SD_BDLPL), 0);
    CsSstHdaWrite32(Dsp, SdRegB(Base, HDA_SD_BDLPU), 0);
    CsSstHdaWrite32(Dsp, SdRegB(Base, HDA_SD_CBL), 0);
    CsSstHdaWrite16(Dsp, SdRegB(Base, HDA_SD_LVI), 0);
    CsSstHdaWrite8(Dsp, SdRegB(Base, HDA_SD_CTL), HDA_SD_CTL_SRST);
    for (ULONG i = 0; i < 1000; i++) {
        if (CsSstHdaRead8(Dsp, SdRegB(Base, HDA_SD_CTL)) & HDA_SD_CTL_SRST) { break; }
        KeStallExecutionProcessor(3);
    }
    CsSstHdaWrite8(Dsp, SdRegB(Base, HDA_SD_CTL), 0);
    for (ULONG i = 0; i < 1000; i++) {
        if ((CsSstHdaRead8(Dsp, SdRegB(Base, HDA_SD_CTL)) & HDA_SD_CTL_SRST) == 0) { break; }
        KeStallExecutionProcessor(3);
    }
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaCapturePrepareMdl(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                          _In_ ULONG PeriodBytes, _In_ USHORT SdFormat)
{
    PAGED_CODE();
    if (!Dsp->HdaBarBase || !Mdl || BufBytes == 0 || PeriodBytes == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    ULONG numPages = (BufBytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (numPages == 0 || numPages > (PAGE_SIZE / sizeof(HDA_BDLE))) {
        return STATUS_INVALID_PARAMETER;
    }
    ULONG base = Dsp->HdaCapStreamBase;

    PHYSICAL_ADDRESS high; high.QuadPart = 0xFFFFFFFF;
    PVOID bdl = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!bdl) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(bdl, PAGE_SIZE);
    Dsp->HdaCapBdl   = bdl;
    Dsp->HdaCapBdlPa = MmGetPhysicalAddress(bdl);

    PPFN_NUMBER pfn = MmGetMdlPfnArray(Mdl);
    PHDA_BDLE e = (PHDA_BDLE)bdl;
    ULONG off = 0;
    for (ULONG i = 0; i < numPages; i++) {
        PHYSICAL_ADDRESS pa; pa.QuadPart = ((ULONGLONG)pfn[i]) << PAGE_SHIFT;
        ULONG len = PAGE_SIZE;
        if (off + len > BufBytes) { len = BufBytes - off; }
        e[i].AddrLow  = pa.LowPart;
        e[i].AddrHigh = pa.HighPart;
        e[i].Length   = len;
        off += len;
        e[i].Ioc = ((off % PeriodBytes) == 0 || off == BufBytes) ? 1 : 0;
    }

    // SOF host-buffer page table (same packed 20-bit-PFN format as playback; the
    // firmware host gateway needs it for capture too). Buffer must be < 4 GB.
    {
        ULONG ptBytes = (5 * numPages + 1) / 2;
        if (ptBytes > PAGE_SIZE) { MmFreeContiguousMemory(bdl); Dsp->HdaCapBdl = NULL; return STATUS_INVALID_PARAMETER; }
        PVOID pt = MmAllocateContiguousMemory(PAGE_SIZE, high);
        if (!pt) { MmFreeContiguousMemory(bdl); Dsp->HdaCapBdl = NULL; return STATUS_INSUFFICIENT_RESOURCES; }
        RtlZeroMemory(pt, PAGE_SIZE);
        PUCHAR tbl = (PUCHAR)pt;
        for (ULONG i = 0; i < numPages; i++) {
            ULONG p   = (ULONG)(pfn[i] & 0xFFFFF);
            ULONG idx = (5 * i) >> 1;
            ULONG* slot = (ULONG*)(tbl + idx);
            if (i & 1) { *slot = ((*slot) & 0xF) | (p << 4); }
            else       { *slot = p; }
        }
        Dsp->HdaCapPageTable   = pt;
        Dsp->HdaCapPageTablePa = MmGetPhysicalAddress(pt);
        Dsp->HdaCapPageCount   = numPages;
    }

    HdaStreamResetBase(Dsp, base);
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_BDLPL), HDA_BDLPL_ALIGN(Dsp->HdaCapBdlPa.LowPart));
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_BDLPU), Dsp->HdaCapBdlPa.HighPart);
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_CBL), BufBytes);
    CsSstHdaWrite16(Dsp, SdRegB(base, HDA_SD_LVI), (USHORT)(numPages - 1));
    CsSstHdaWrite16(Dsp, SdRegB(base, HDA_SD_FORMAT), SdFormat);
    CsSstHdaUpdateBits32(Dsp, SdRegB(base, HDA_SD_CTL),
                         HDA_SD_CTL_STREAM_MASK, HDA_SD_CTL_STREAM(Dsp->HdaCapStreamTag));
    if (Dsp->HdaPpBase) {   // route the input stream to the DSP pipe
        ULONG pmask = HDA_PP_PPCTL_PROCEN(Dsp->HdaCapStreamIndex);
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL, pmask, pmask);
    }

    DBGPRINT("hda capture prepared: pages=%lu buf=0x%x period=0x%x base=0x%x fmt=0x%04x tag=%lu",
             numPages, BufBytes, PeriodBytes, base, SdFormat, Dsp->HdaCapStreamTag);
    return STATUS_SUCCESS;
}

VOID
CsSstHdaCaptureRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable)
{
    if (!Dsp->HdaBarBase || Dsp->HdaCapStreamBase == 0) { return; }
    ULONG base = Dsp->HdaCapStreamBase;
    UCHAR ctl = CsSstHdaRead8(Dsp, SdRegB(base, HDA_SD_CTL));
    if (Enable) { ctl |= (UCHAR)HDA_SD_CTL_RUN; }
    else        { ctl &= (UCHAR)~HDA_SD_CTL_RUN; }
    CsSstHdaWrite8(Dsp, SdRegB(base, HDA_SD_CTL), ctl);
}

VOID
CsSstHdaCaptureLpib(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp->HdaBarBase || Dsp->HdaCapStreamBase == 0) { return; }
    Dsp->DiagCapLpib  = CsSstHdaRead32(Dsp, SdRegB(Dsp->HdaCapStreamBase, HDA_SD_LPIB));
    Dsp->DiagCapSdCtl = CsSstHdaRead32(Dsp, SdRegB(Dsp->HdaCapStreamBase, HDA_SD_CTL));
}

VOID
CsSstHdaCaptureCleanup(_In_ PCSSST_DSP Dsp)
{
    if (Dsp->HdaBarBase && Dsp->HdaCapStreamBase) {
        CsSstHdaCaptureRun(Dsp, FALSE);
        if (Dsp->HdaPpBase) {
            CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL,
                                 HDA_PP_PPCTL_PROCEN(Dsp->HdaCapStreamIndex), 0);
        }
        HdaStreamResetBase(Dsp, Dsp->HdaCapStreamBase);
    }
    if (Dsp->HdaCapBdl)       { MmFreeContiguousMemory(Dsp->HdaCapBdl);       Dsp->HdaCapBdl = NULL; }
    if (Dsp->HdaCapPageTable) { MmFreeContiguousMemory(Dsp->HdaCapPageTable); Dsp->HdaCapPageTable = NULL; }
    Dsp->HdaCapPageCount = 0;
}

// Set up + run the SOF firmware DMA-trace HDA input stream on SD index 2 / tag 3,
// over the trace buffer (Mdl/BufBytes). Builds the BDL + SOF host-buffer page table and
// starts the DMA (format 0 = 8-bit mono raw byte stream). Mirrors the capture prepare.
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaTracePrepare(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes)
{
    PAGED_CODE();
    if (!Dsp->HdaBarBase || !Mdl || BufBytes == 0) { return STATUS_INVALID_PARAMETER; }
    ULONG numPages = (BufBytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (numPages == 0 || numPages > (PAGE_SIZE / sizeof(HDA_BDLE))) { return STATUS_INVALID_PARAMETER; }

    Dsp->SofTraceStreamTag  = 2;   // input SD index 1 => tag 2 (firmware maps tag-1 = SD idx)
    Dsp->SofTraceStreamBase = HDA_SD_BASE + 1 * HDA_SD_INTERVAL;   // input SD index 1
    ULONG base = Dsp->SofTraceStreamBase;

    PHYSICAL_ADDRESS high; high.QuadPart = 0xFFFFFFFF;
    PVOID bdl = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!bdl) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(bdl, PAGE_SIZE);
    Dsp->SofTraceBdl   = bdl;
    Dsp->SofTraceBdlPa = MmGetPhysicalAddress(bdl);

    PPFN_NUMBER pfn = MmGetMdlPfnArray(Mdl);
    PHDA_BDLE e = (PHDA_BDLE)bdl;
    ULONG off = 0;
    for (ULONG i = 0; i < numPages; i++) {
        PHYSICAL_ADDRESS pa; pa.QuadPart = ((ULONGLONG)pfn[i]) << PAGE_SHIFT;
        ULONG len = PAGE_SIZE;
        if (off + len > BufBytes) { len = BufBytes - off; }
        e[i].AddrLow = pa.LowPart; e[i].AddrHigh = pa.HighPart; e[i].Length = len;
        off += len; e[i].Ioc = 0;
    }
    {
        ULONG ptBytes = (5 * numPages + 1) / 2;
        if (ptBytes > PAGE_SIZE) { MmFreeContiguousMemory(bdl); Dsp->SofTraceBdl = NULL; return STATUS_INVALID_PARAMETER; }
        PVOID pt = MmAllocateContiguousMemory(PAGE_SIZE, high);
        if (!pt) { MmFreeContiguousMemory(bdl); Dsp->SofTraceBdl = NULL; return STATUS_INSUFFICIENT_RESOURCES; }
        RtlZeroMemory(pt, PAGE_SIZE);
        PUCHAR tbl = (PUCHAR)pt;
        for (ULONG i = 0; i < numPages; i++) {
            ULONG p   = (ULONG)(pfn[i] & 0xFFFFF);
            ULONG idx = (5 * i) >> 1;
            ULONG* slot = (ULONG*)(tbl + idx);
            if (i & 1) { *slot = ((*slot) & 0xF) | (p << 4); }
            else       { *slot = p; }
        }
        Dsp->SofTracePageTable   = pt;
        Dsp->SofTracePageTablePa = MmGetPhysicalAddress(pt);
        Dsp->SofTracePageCount   = numPages;
    }

    HdaStreamResetBase(Dsp, base);
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_BDLPL), HDA_BDLPL_ALIGN(Dsp->SofTraceBdlPa.LowPart));
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_BDLPU), Dsp->SofTraceBdlPa.HighPart);
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_CBL), BufBytes);
    CsSstHdaWrite16(Dsp, SdRegB(base, HDA_SD_LVI), (USHORT)(numPages - 1));
    CsSstHdaWrite16(Dsp, SdRegB(base, HDA_SD_FORMAT), 0);     // 8-bit/mono = raw byte stream
    CsSstHdaUpdateBits32(Dsp, SdRegB(base, HDA_SD_CTL),
                         HDA_SD_CTL_STREAM_MASK, HDA_SD_CTL_STREAM(Dsp->SofTraceStreamTag));
    if (Dsp->HdaPpBase) {
        ULONG pmask = HDA_PP_PPCTL_PROCEN(1);
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL, pmask, pmask);
    }
    CsSstHdaUpdateBits32(Dsp, SdRegB(base, HDA_SD_CTL), HDA_SD_CTL_RUN, HDA_SD_CTL_RUN);
    DBGPRINT("hda trace prepared: pages=%lu buf=0x%x base=0x%x tag=%lu",
             numPages, BufBytes, base, Dsp->SofTraceStreamTag);
    return STATUS_SUCCESS;
}

// Set up the headset SSP0 clock OUTPUT stream on a dedicated 2nd output SD (index iss+1,
// tag 2 per the cAVS tag=SD_index+1 rule). Mirrors CsSstHdaAudioPrepareMdl but on HdaHs*.
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaHeadsetPrepare(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                       _In_ ULONG PeriodBytes, _In_ USHORT SdFormat)
{
    PAGED_CODE();
    if (!Dsp->HdaBarBase || !Mdl || BufBytes == 0 || PeriodBytes == 0) { return STATUS_INVALID_PARAMETER; }
    ULONG numPages = (BufBytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (numPages == 0 || numPages > (PAGE_SIZE / sizeof(HDA_BDLE))) { return STATUS_INVALID_PARAMETER; }

    // Headset on the 2nd output SD => tag 2 (speaker is iss+0/tag 1). NOTE (2026-10-28): the SOF
    // fw host-DMA ("hda-dmac") fails this stream's PCM_PARAMS with "no free channel"/-19 under
    // host-out channel pressure (e.g. fw-trace or the speaker stream holding channels) - the
    // real headset-silence root cause lives here, in host-out DMA channel allocation, NOT codec.
    Dsp->HdaHsStreamIndex = Dsp->HdaStreamIndex + 1;      // 2nd output SD (speaker is iss+0)
    Dsp->HdaHsStreamTag   = 2;                            // output SD iss+1 => tag 2
    Dsp->HdaHsStreamBase  = HDA_SD_BASE + Dsp->HdaHsStreamIndex * HDA_SD_INTERVAL;
    ULONG base = Dsp->HdaHsStreamBase;

    PHYSICAL_ADDRESS high; high.QuadPart = 0xFFFFFFFF;
    PVOID bdl = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!bdl) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(bdl, PAGE_SIZE);
    Dsp->HdaHsBdl   = bdl;
    Dsp->HdaHsBdlPa = MmGetPhysicalAddress(bdl);

    PPFN_NUMBER pfn = MmGetMdlPfnArray(Mdl);
    PHDA_BDLE e = (PHDA_BDLE)bdl;
    ULONG off = 0;
    for (ULONG i = 0; i < numPages; i++) {
        PHYSICAL_ADDRESS pa; pa.QuadPart = ((ULONGLONG)pfn[i]) << PAGE_SHIFT;
        ULONG len = PAGE_SIZE;
        if (off + len > BufBytes) { len = BufBytes - off; }
        e[i].AddrLow = pa.LowPart; e[i].AddrHigh = pa.HighPart; e[i].Length = len;
        off += len;
        e[i].Ioc = ((off % PeriodBytes) == 0 || off == BufBytes) ? 1 : 0;
    }
    {
        ULONG ptBytes = (5 * numPages + 1) / 2;
        if (ptBytes > PAGE_SIZE) { MmFreeContiguousMemory(bdl); Dsp->HdaHsBdl = NULL; return STATUS_INVALID_PARAMETER; }
        PVOID pt = MmAllocateContiguousMemory(PAGE_SIZE, high);
        if (!pt) { MmFreeContiguousMemory(bdl); Dsp->HdaHsBdl = NULL; return STATUS_INSUFFICIENT_RESOURCES; }
        RtlZeroMemory(pt, PAGE_SIZE);
        PUCHAR tbl = (PUCHAR)pt;
        for (ULONG i = 0; i < numPages; i++) {
            ULONG p   = (ULONG)(pfn[i] & 0xFFFFF);
            ULONG idx = (5 * i) >> 1;
            ULONG* slot = (ULONG*)(tbl + idx);
            if (i & 1) { *slot = ((*slot) & 0xF) | (p << 4); }
            else       { *slot = p; }
        }
        Dsp->HdaHsPageTable   = pt;
        Dsp->HdaHsPageTablePa = MmGetPhysicalAddress(pt);
        Dsp->HdaHsPageCount   = numPages;
    }

    HdaStreamResetBase(Dsp, base);
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_BDLPL), HDA_BDLPL_ALIGN(Dsp->HdaHsBdlPa.LowPart));
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_BDLPU), Dsp->HdaHsBdlPa.HighPart);
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_CBL), BufBytes);
    CsSstHdaWrite16(Dsp, SdRegB(base, HDA_SD_LVI), (USHORT)(numPages - 1));
    CsSstHdaWrite16(Dsp, SdRegB(base, HDA_SD_FORMAT), SdFormat);
    CsSstHdaUpdateBits32(Dsp, SdRegB(base, HDA_SD_CTL),
                         HDA_SD_CTL_STREAM_MASK, HDA_SD_CTL_STREAM(Dsp->HdaHsStreamTag));
    if (Dsp->HdaPpBase) {
        ULONG pmask = HDA_PP_PPCTL_PROCEN(Dsp->HdaHsStreamIndex);
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL, pmask, pmask);
    }
    DBGPRINT("hda headset-clk prepared: pages=%lu buf=0x%x base=0x%x fmt=0x%04x tag=%lu",
             numPages, BufBytes, base, SdFormat, Dsp->HdaHsStreamTag);
    return STATUS_SUCCESS;
}

VOID
CsSstHdaHeadsetRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable)
{
    if (!Dsp->HdaBarBase || Dsp->HdaHsStreamBase == 0) { return; }
    ULONG base = Dsp->HdaHsStreamBase;
    CsSstHdaUpdateBits32(Dsp, SdRegB(base, HDA_SD_CTL), HDA_SD_CTL_RUN, Enable ? HDA_SD_CTL_RUN : 0);
}

//============================================================================
// HDMI/DP playback: host output SD (iss+2, tag 3 - speaker is tag 1, headset tag 2) feeding
// the DSP, plus the same-index link DMA that carries the DSP's HDMI DAI output over HD-Audio
// link 0 to the display codec (PPLC block, decoupled from the host DMA by PROCEN).
//============================================================================
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaHdmiPrepare(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                    _In_ ULONG PeriodBytes, _In_ USHORT SdFormat)
{
    PAGED_CODE();
    if (!Dsp->HdaBarBase || !Mdl || BufBytes == 0 || PeriodBytes == 0) { return STATUS_INVALID_PARAMETER; }
    ULONG numPages = (BufBytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (numPages == 0 || numPages > (PAGE_SIZE / sizeof(HDA_BDLE))) { return STATUS_INVALID_PARAMETER; }

    // 3rd output SD => tag 3.
    const ULONG tag = 3;
    Dsp->HdaHdmiStreamIndex = Dsp->HdaStreamIndex + tag - 1;
    Dsp->HdaHdmiStreamTag   = tag;                        // output SD iss+(tag-1) => tag
    Dsp->HdaHdmiStreamBase  = HDA_SD_BASE + Dsp->HdaHdmiStreamIndex * HDA_SD_INTERVAL;
    ULONG base = Dsp->HdaHdmiStreamBase;

    PHYSICAL_ADDRESS high; high.QuadPart = 0xFFFFFFFF;
    PVOID bdl = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!bdl) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(bdl, PAGE_SIZE);
    PVOID pt = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!pt) { MmFreeContiguousMemory(bdl); return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(pt, PAGE_SIZE);
    Dsp->HdaHdmiBdl         = bdl;
    Dsp->HdaHdmiBdlPa       = MmGetPhysicalAddress(bdl);
    Dsp->HdaHdmiPageTable   = pt;
    Dsp->HdaHdmiPageTablePa = MmGetPhysicalAddress(pt);
    Dsp->HdaHdmiPageCount   = numPages;

    PPFN_NUMBER pfn = MmGetMdlPfnArray(Mdl);
    PHDA_BDLE e = (PHDA_BDLE)bdl;
    PUCHAR tbl = (PUCHAR)pt;
    ULONG off = 0;
    for (ULONG i = 0; i < numPages; i++) {
        PHYSICAL_ADDRESS pa; pa.QuadPart = ((ULONGLONG)pfn[i]) << PAGE_SHIFT;
        ULONG len = PAGE_SIZE;
        if (off + len > BufBytes) { len = BufBytes - off; }
        e[i].AddrLow = pa.LowPart; e[i].AddrHigh = pa.HighPart; e[i].Length = len;
        off += len;
        e[i].Ioc = ((off % PeriodBytes) == 0 || off == BufBytes) ? 1 : 0;
        // SOF host page table: 20-bit PFNs packed 2.5 bytes apart.
        ULONG p = (ULONG)(pfn[i] & 0xFFFFF);
        ULONG* slot = (ULONG*)(tbl + ((5 * i) >> 1));
        if (i & 1) { *slot = ((*slot) & 0xF) | (p << 4); }
        else       { *slot = p; }
    }

    HdaStreamResetBase(Dsp, base);
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_BDLPL), HDA_BDLPL_ALIGN(Dsp->HdaHdmiBdlPa.LowPart));
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_BDLPU), Dsp->HdaHdmiBdlPa.HighPart);
    CsSstHdaWrite32(Dsp, SdRegB(base, HDA_SD_CBL), BufBytes);
    CsSstHdaWrite16(Dsp, SdRegB(base, HDA_SD_LVI), (USHORT)(numPages - 1));
    CsSstHdaWrite16(Dsp, SdRegB(base, HDA_SD_FORMAT), SdFormat);
    CsSstHdaUpdateBits32(Dsp, SdRegB(base, HDA_SD_CTL),
                         HDA_SD_CTL_STREAM_MASK, HDA_SD_CTL_STREAM(Dsp->HdaHdmiStreamTag));
    if (Dsp->HdaPpBase) {   // host DMA -> DSP; the link DMA of this index runs independently
        ULONG pmask = HDA_PP_PPCTL_PROCEN(Dsp->HdaHdmiStreamIndex);
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL, pmask, pmask);
    }
    DBGPRINT("hda hdmi prepared: pages=%lu buf=0x%x base=0x%x fmt=0x%04x tag=%lu",
             numPages, BufBytes, base, SdFormat, Dsp->HdaHdmiStreamTag);
    return STATUS_SUCCESS;
}

VOID
CsSstHdaHdmiRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable)
{
    if (!Dsp->HdaBarBase || Dsp->HdaHdmiStreamBase == 0) { return; }
    CsSstHdaUpdateBits32(Dsp, SdRegB(Dsp->HdaHdmiStreamBase, HDA_SD_CTL), HDA_SD_CTL_RUN,
                         Enable ? HDA_SD_CTL_RUN : 0);
}

VOID
CsSstHdaHdmiCleanup(_In_ PCSSST_DSP Dsp)
{
    if (Dsp->HdaHdmiBdl)       { MmFreeContiguousMemory(Dsp->HdaHdmiBdl);       Dsp->HdaHdmiBdl = NULL; }
    if (Dsp->HdaHdmiPageTable) { MmFreeContiguousMemory(Dsp->HdaHdmiPageTable); Dsp->HdaHdmiPageTable = NULL; }
    Dsp->HdaHdmiPageCount = 0;
}

VOID
CsSstHdaHdmiLinkSetup(_In_ PCSSST_DSP Dsp, _In_ USHORT LinkFormat)
{
    if (!Dsp->HdaBarBase || !Dsp->HdaPpBase || Dsp->HdaHdmiStreamTag == 0) { return; }
    // PPLC blocks follow the per-stream PPHC blocks: PP + 0x10 + 0x10 * num_streams + 0x10 * idx.
    ULONG gcap = Dsp->HdaGcap;
    ULONG numStreams = HDA_GCAP_ISS(gcap) + HDA_GCAP_OSS(gcap) + HDA_GCAP_BSS(gcap);
    ULONG lb = Dsp->HdaPpBase + HDA_PPLC_BASE + HDA_PPLC_INTERVAL * numStreams +
               HDA_PPLC_INTERVAL * Dsp->HdaHdmiStreamIndex;
    Dsp->HdaHdmiLinkBase = lb;

    // Reset the link stream: RUN off, STRST pulse (as hdac_ext_stream reset).
    CsSstHdaUpdateBits32(Dsp, lb + HDA_PPLC_CTL, HDA_PPLC_CTL_RUN, 0);
    CsSstHdaUpdateBits32(Dsp, lb + HDA_PPLC_CTL, HDA_PPLC_CTL_STRST, HDA_PPLC_CTL_STRST);
    for (ULONG i = 0; i < 50 && !(CsSstHdaRead32(Dsp, lb + HDA_PPLC_CTL) & HDA_PPLC_CTL_STRST); i++) {
        KeStallExecutionProcessor(3);
    }
    CsSstHdaUpdateBits32(Dsp, lb + HDA_PPLC_CTL, HDA_PPLC_CTL_STRST, 0);
    for (ULONG i = 0; i < 50 && (CsSstHdaRead32(Dsp, lb + HDA_PPLC_CTL) & HDA_PPLC_CTL_STRST); i++) {
        KeStallExecutionProcessor(3);
    }
    // Stream tag + link format (the codec converter is set to the same tag and format).
    CsSstHdaUpdateBits32(Dsp, lb + HDA_PPLC_CTL, HDA_SD_CTL_STREAM_MASK,
                         HDA_SD_CTL_STREAM(Dsp->HdaHdmiStreamTag));
    CsSstHdaWrite16(Dsp, lb + HDA_PPLC_FMT, LinkFormat);
    if (Dsp->HdaMlBase) {
        ULONG losidv = Dsp->HdaMlBase + HDA_ML_LINK(0) + HDA_ML_LOSIDV;
        USHORT bit = (USHORT)(1u << Dsp->HdaHdmiStreamTag);
        CsSstHdaWrite16(Dsp, losidv, (USHORT)(CsSstHdaRead16(Dsp, losidv) | bit));
    }
}

VOID
CsSstHdaHdmiLinkRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable)
{
    if (!Dsp->HdaBarBase || Dsp->HdaHdmiLinkBase == 0) { return; }
    CsSstHdaUpdateBits32(Dsp, Dsp->HdaHdmiLinkBase + HDA_PPLC_CTL, HDA_PPLC_CTL_RUN,
                         Enable ? HDA_PPLC_CTL_RUN : 0);
}

VOID
CsSstHdaHdmiLinkRelease(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp->HdaBarBase || Dsp->HdaHdmiStreamTag == 0) { return; }
    if (Dsp->HdaMlBase) {
        ULONG losidv = Dsp->HdaMlBase + HDA_ML_LINK(0) + HDA_ML_LOSIDV;
        USHORT bit = (USHORT)(1u << Dsp->HdaHdmiStreamTag);
        CsSstHdaWrite16(Dsp, losidv, (USHORT)(CsSstHdaRead16(Dsp, losidv) & ~bit));
    }
}
