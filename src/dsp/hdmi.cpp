/*++
    dsp/hdmi.cpp - HDMI/DisplayPort playback through the DSP and the display-audio codec.

    Path: host output DMA (WaveRT ring) -> DSP HDMI pipeline (host -> volume -> HDA link
    DAI, replayed from the board topology) -> link DMA over HD-Audio link 0 -> the GPU's
    display codec converter -> pin -> display port. The DSP owns the samples; the host
    programs the host DMA, the link DMA (stream tag + format + link stream-id mapping) and
    the codec, in the order the Linux SOF driver uses (IPC3, sound/soc/sof/intel/hda-dai.c
    as a specification; no GPL code is copied):

      start: link DMA reset/setup + LOSIDV, DAI_CONFIG(HW_PARAMS, link channel = tag - 1),
             PCM_PARAMS(host), codec stream setup, link RUN, host RUN, TRIGGER_START
      stop:  TRIGGER_STOP, host stop, PCM_FREE, link stop, DAI_CONFIG(HW_FREE), LOSIDV clear,
             codec converter detached
--*/
#include "sof_ipc.h"
#include "hda_regs.h"

extern "C" VOID CsSstPublishMemDump(_In_ PCWSTR Prefix, _In_reads_(Count) const ULONG* Data, _In_ ULONG Count);

// Link + codec format: 48 kHz, 24 significant bits in a 32-bit container, 2 channels (the
// display codec's sig_bits; Linux format_val 0x31). Host SD: 48 kHz, 32-bit container, 2ch.
#define CSSST_HDMI_LINK_FORMAT  0x0031
#define CSSST_HDMI_HOST_FORMAT  0x0041

static VOID HdmiUnwind(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN PcmSet, _In_ BOOLEAN DaiSet)
{
    LONG e = 0;
    CsSstHdaHdmiRun(Dsp, FALSE);
    if (PcmSet) { (VOID)CsSstSofTrigger(Dsp, CSSST_HDMI_HOST_COMPID, CSSST_SOF_PCM_FREE, &e); }
    CsSstHdaHdmiLinkRun(Dsp, FALSE);
    if (DaiSet) {
        (VOID)CsSstSofDaiConfigHda(Dsp, CSSST_HDMI_DAI_INDEX, CSSST_SOF_DAI_FLAGS_HW_FREE, 0xFFFFFFFF, &e);
    }
    CsSstHdaHdmiLinkRelease(Dsp);
    CsSstHdmiCodecStreamCleanup(Dsp);
    CsSstHdaHdmiCleanup(Dsp);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspHdmiStart(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes, _In_ ULONG PeriodBytes,
                  _In_ ULONG Bits)
{
    PAGED_CODE();
    if (!Dsp || (!Dsp->PlaybackReady && !Dsp->ReinitPending)) { return STATUS_DEVICE_NOT_READY; }
    // After a Modern Standby power-down the DSP is re-initialized on the first stream start
    // (as for the speaker); the bring-up also re-initializes the display codec.
    if (!Dsp->PlaybackReady) {
        NTSTATUS rr = CsSstDspEnsureReady(Dsp);
        if (!NT_SUCCESS(rr)) { return rr; }
    }
    if (!Dsp->HdmiCodecReady) { return STATUS_DEVICE_NOT_READY; }
    // Host ring format -> host SD format + SOF frame format (valid / container bytes). The DSP's
    // volume stage converts it to the s32le the HDA link DAI runs.
    USHORT hostFmt; ULONG frameFmt, validBytes, containerBytes;
    switch (Bits) {
    case 16: hostFmt = 0x0011; frameFmt = 0; validBytes = 2; containerBytes = 2; break;   // S16_LE
    case 24: hostFmt = CSSST_HDMI_HOST_FORMAT; frameFmt = 1; validBytes = 3; containerBytes = 4; break;   // S24_4LE
    case 32: hostFmt = CSSST_HDMI_HOST_FORMAT; frameFmt = 2; validBytes = 4; containerBytes = 4; break;   // S32_LE
    default: return STATUS_NOT_SUPPORTED;
    }
    // The HDMI pipeline is the last one in the replay; it exists only if nothing failed.
    if (Dsp->ReplayFailIndex != 0xFFFFFFFF) { return STATUS_DEVICE_NOT_READY; }

    CsSstHdmiLock(Dsp);
    if (Dsp->HdmiStreamActive) { CsSstHdmiUnlock(Dsp); return STATUS_DEVICE_BUSY; }
    if (!Dsp->HdmiConnected) { (VOID)CsSstHdmiSense(Dsp); }
    if (!Dsp->HdmiConnected) { CsSstHdmiUnlock(Dsp); return STATUS_DEVICE_NOT_CONNECTED; }

    LONG de = 0, pe = 0, te = 0;
    BOOLEAN daiSet = FALSE, pcmSet = FALSE;
    NTSTATUS st = CsSstHdaHdmiPrepare(Dsp, Mdl, BufBytes, PeriodBytes, hostFmt);
    if (NT_SUCCESS(st)) {
        const ULONG tag = Dsp->HdaHdmiStreamTag;
        CsSstHdaHdmiLinkSetup(Dsp, CSSST_HDMI_LINK_FORMAT);
        st = CsSstSofDaiConfigHda(Dsp, CSSST_HDMI_DAI_INDEX, CSSST_SOF_DAI_FLAGS_HDA_START, tag - 1, &de);
        if (NT_SUCCESS(st) && de != 0) { st = STATUS_UNSUCCESSFUL; }
        daiSet = NT_SUCCESS(st);
        if (NT_SUCCESS(st)) {
            st = CsSstSofPcmParams(Dsp, CSSST_HDMI_HOST_COMPID, tag,
                                   Dsp->HdaHdmiPageTablePa.LowPart, Dsp->HdaHdmiPageCount, BufBytes,
                                   PeriodBytes, 48000, 2, frameFmt, validBytes, containerBytes,
                                   /*dir=PLAYBACK*/0, &pe);
            if (NT_SUCCESS(st) && pe != 0) { st = STATUS_UNSUCCESSFUL; }
            pcmSet = NT_SUCCESS(st);
        }
        if (NT_SUCCESS(st)) { st = CsSstHdmiCodecStreamSetup(Dsp, tag, CSSST_HDMI_LINK_FORMAT); }
        if (NT_SUCCESS(st)) {
            CsSstHdaHdmiLinkRun(Dsp, TRUE);
            CsSstHdaHdmiRun(Dsp, TRUE);
            st = CsSstSofTrigger(Dsp, CSSST_HDMI_HOST_COMPID, CSSST_SOF_TRIG_START, &te);
            if (NT_SUCCESS(st) && te != 0) { st = STATUS_UNSUCCESSFUL; }
        }
        if (NT_SUCCESS(st)) {
            LONG ve = 0;
            (VOID)CsSstSofCompSetVolume(Dsp, CSSST_HDMI_VOL_COMPID, 2, Dsp->HdmiGainQ16, &ve);
            Dsp->HdmiStreamActive = TRUE;
        } else {
            HdmiUnwind(Dsp, pcmSet, daiSet);
        }
    }
    Dsp->DiagHdmiDaiErr  = de;
    Dsp->DiagHdmiPcmErr  = pe;
    Dsp->DiagHdmiTrigErr = te;
    CsSstHdmiUnlock(Dsp);
    DBGPRINT("hdmi: start st=0x%08x dai=%d pcm=%d trig=%d", st, de, pe, te);
    return st;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstDspHdmiStop(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp) { return; }
    CsSstHdmiLock(Dsp);
    if (Dsp->HdmiStreamActive) {
        LONG e = 0;
        (VOID)CsSstSofTrigger(Dsp, CSSST_HDMI_HOST_COMPID, CSSST_SOF_TRIG_STOP, &e);
        HdmiUnwind(Dsp, TRUE, TRUE);
        Dsp->HdmiStreamActive = FALSE;
    }
    CsSstHdmiUnlock(Dsp);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
ULONG
CsSstDspHdmiLpib(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp || !Dsp->HdmiStreamActive || Dsp->HdaHdmiStreamBase == 0) { return 0; }
    return CsSstHdaRead32(Dsp, Dsp->HdaHdmiStreamBase + HDA_SD_LPIB);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspHdmiTone(_In_ PCSSST_DSP Dsp, _In_ ULONG DurationMs)
{
    PAGED_CODE();
    if (!Dsp) { return STATUS_DEVICE_NOT_READY; }

    // 50 ms of a 440 Hz square wave, looped: 2400 frames x 2 ch x S24_4LE at ~-18 dBFS.
    const ULONG frames = 2400, bytes = frames * 8, period = bytes / 2;
    PHYSICAL_ADDRESS lo; lo.QuadPart = 0;
    PHYSICAL_ADDRESS hi; hi.QuadPart = 0xFFFFFFFF;
    PHYSICAL_ADDRESS bnd; bnd.QuadPart = 0;
    PVOID va = MmAllocateContiguousMemorySpecifyCache(bytes, lo, hi, bnd, MmNonCached);
    if (!va) { return STATUS_INSUFFICIENT_RESOURCES; }
    {
        PULONG s = (PULONG)va;
        const LONG amp = 0x00100000;
        const ULONG cycles = 22;                                                 // 440 Hz
        for (ULONG f = 0; f < frames; f++) {
            LONG v = (((f * cycles) % frames) < frames / 2) ? amp : -amp;
            s[f * 2 + 0] = (ULONG)v;
            s[f * 2 + 1] = (ULONG)v;
        }
    }
    PMDL mdl = IoAllocateMdl(va, bytes, FALSE, FALSE, NULL);
    if (!mdl) { MmFreeContiguousMemorySpecifyCache(va, bytes, MmNonCached); return STATUS_INSUFFICIENT_RESOURCES; }
    {
        PFN_NUMBER basePfn = (PFN_NUMBER)((ULONGLONG)MmGetPhysicalAddress(va).QuadPart >> PAGE_SHIFT);
        PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
        for (ULONG i = 0; i < (bytes + PAGE_SIZE - 1) / PAGE_SIZE; i++) { pfns[i] = basePfn + i; }
        mdl->MdlFlags |= MDL_PAGES_LOCKED;
    }

    // HdmiTone: start status, dai/pcm/trigger errors, host DMA linear position advance (PPHC
    // LLP), link DMA linear position advance (PPLC LLP), host SD CTL/STS at the end, LPIB.
    ULONG r[8] = { 0 };
    NTSTATUS st = CsSstDspHdmiStart(Dsp, mdl, bytes, period, 24);
    r[0] = (ULONG)st;
    if (NT_SUCCESS(st)) {
        // PPHC (host side) block of the stream: PP + 0x10 + 0x10 * idx; LLPL at +0.
        const ULONG hlp = Dsp->HdaPpBase + HDA_PPLC_BASE + HDA_PPLC_INTERVAL * Dsp->HdaHdmiStreamIndex;
        ULONG hllp0 = CsSstHdaRead32(Dsp, hlp);
        ULONG llp0  = CsSstHdaRead32(Dsp, Dsp->HdaHdmiLinkBase + 0x08);   // PPLCLLPL
        LARGE_INTEGER d; d.QuadPart = -(LONGLONG)DurationMs * 10000;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        CsSstHdmiLock(Dsp);
        CsSstHdmiCodecDump(Dsp);   // codec state while streaming
        CsSstHdmiUnlock(Dsp);
        ULONG hllp1 = CsSstHdaRead32(Dsp, hlp);
        ULONG llp1  = CsSstHdaRead32(Dsp, Dsp->HdaHdmiLinkBase + 0x08);
        r[4] = hllp1 - hllp0;
        r[5] = llp1 - llp0;
        r[6] = CsSstHdaRead32(Dsp, Dsp->HdaHdmiStreamBase + HDA_SD_CTL);
        r[7] = CsSstHdaRead32(Dsp, Dsp->HdaHdmiStreamBase + HDA_SD_LPIB);
        CsSstDspHdmiStop(Dsp);
    }
    r[1] = (ULONG)Dsp->DiagHdmiDaiErr;
    r[2] = (ULONG)Dsp->DiagHdmiPcmErr;
    r[3] = (ULONG)Dsp->DiagHdmiTrigErr;
    CsSstPublishMemDump(L"HdmiTone", r, 8);

    IoFreeMdl(mdl);
    MmFreeContiguousMemorySpecifyCache(va, bytes, MmNonCached);
    return st;
}
