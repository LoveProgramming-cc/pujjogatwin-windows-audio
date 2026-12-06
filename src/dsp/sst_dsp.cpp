#include "puj_dai.h"
/*++
    dsp/sst_dsp.cpp - DSP core: platform table, power-up, firmware load, IPC and
    pipeline bring-up for each supported cAVS generation. The Linux AVS/SOF drivers
    were used as a register/IPC *specification* (not source).
--*/
#include "sst_dsp.h"
#include "cavs_regs.h"
#include "cavs18_regs.h"
#include "cavs20_regs.h"
#include "hda_regs.h"
#include "sst_ipc.h"
#include "sof_ipc.h"
#include "sof_tplg.h"

// Diagnostic publisher (implemented in driver.cpp).
extern "C" VOID CsSstPublishMemDump(_In_ PCWSTR Prefix,
                                    _In_reads_(Count) const ULONG* Data, _In_ ULONG Count);
extern "C" VOID CsSstPublishBinary(_In_ PCWSTR Name,
                                   _In_reads_bytes_(Len) const VOID* Data, _In_ ULONG Len);
// Speaker amp SD_MODE GPIO control (implemented in driver.cpp) - per-stream power.
#ifdef CSSST_BUILD_PUJ
extern "C" NTSTATUS PujAmpPower(BOOLEAN enable);
#endif
extern "C" VOID CsSstAmpSetGpio(_In_ BOOLEAN On);
extern "C" ULONG CsSstDiagReadDword(_In_ PCWSTR Name, _In_ ULONG Default);
extern "C" ULONG CsSstReadCtlKey(_In_ PCWSTR Name, _In_ ULONG Default);  // stub hive read (LockDone)
extern "C" VOID  CsSstWriteCtlKey(_In_ PCWSTR Name, _In_ ULONG Value);   // stub hive write (LockGo)
// Signal tglrt5682ctl to re-toggle the headset-mic ADC with the SSP0 clock present.
extern "C" VOID CsSstPublishMicApply(_In_ ULONG Counter);
// Signal the cmlrt5682 stub codec that the SSP0 MCLK is live(1)/stopped(0) so its PLL-apply
// poll can lock the RT5682 PLL1 on the live MCLK. See cml-headset-clock-timing.
extern "C" VOID CsSstPublishMclkLive(_In_ ULONG State);
// Power/stream log (adapterpower.cpp, gated PwrLog). Types = CSSST_PWREV_* in adapter.h:
// 1 render start, 2 render stop, 3 capture start, 4 capture stop, 5 DSP re-init,
// 7 controller quiesced (8 re-init deferred is logged by adapterpower.cpp).
extern "C" VOID CsSstPwrEvent(_In_ ULONG Type, _In_ ULONG A, _In_ ULONG B);

//============================================================================
// DSP MMIO access (offsets are relative to the DSP BAR = PCI BAR4)
//============================================================================
static __forceinline ULONG DspRead32(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG*)((PUCHAR)Dsp->BarBase + Offset));
}
static __forceinline VOID DspWrite32(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset, _In_ ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG*)((PUCHAR)Dsp->BarBase + Offset), Value);
}
static __forceinline VOID DspUpdateBits(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset,
                                        _In_ ULONG Mask, _In_ ULONG Value)
{
    ULONG v = DspRead32(Dsp, Offset);
    v = (v & ~Mask) | (Value & Mask);
    DspWrite32(Dsp, Offset, v);
}
// Poll a register until (reg & Mask) == Want, or timeout. PASSIVE/DISPATCH ok.
static NTSTATUS DspPoll(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset, _In_ ULONG Mask,
                        _In_ ULONG Want, _In_ ULONG TimeoutUs)
{
    for (ULONG elapsed = 0; ; elapsed += 10) {
        if ((DspRead32(Dsp, Offset) & Mask) == Want) {
            return STATUS_SUCCESS;
        }
        if (elapsed >= TimeoutUs) {
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(10);
    }
}

// Millisecond-scale register poll (sleeps 1ms between reads; PASSIVE only).
static NTSTATUS DspPollMs(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset, _In_ ULONG Mask,
                          _In_ ULONG Want, _In_ ULONG TimeoutMs)
{
    for (ULONG ms = 0; ; ms++) {
        if ((DspRead32(Dsp, Offset) & Mask) == Want) {
            return STATUS_SUCCESS;
        }
        if (ms >= TimeoutMs) {
            return STATUS_IO_TIMEOUT;
        }
        LARGE_INTEGER d; d.QuadPart = -10000;   // 1 ms
        KeDelayExecutionThread(KernelMode, FALSE, &d);
    }
}

//============================================================================
// cAVS 1.5 backend (Skylake / Kaby Lake / Apollo Lake): ORIGINAL REFERENCE
// IMPLEMENTATION, SUPERSEDED - not bound by any INF, not validated. Exception:
// Cavs15_PowerDown is shared by the Comet Lake and Tiger Lake ops tables.
//============================================================================
// Power up and start DSP core 0 (the boot core), per the SKL power-up sequence:
//   SPA -> wait CPA ; clear CRST -> wait CRST==0 ; clear CSTALL ; verify.
static NTSTATUS
Cavs15_PowerUp(_In_ PCSSST_DSP Dsp)
{
    const ULONG cm = CAVS_DSP_CORE0_MASK;

    // 1) request power-active, wait for current-power-active.
    DspUpdateBits(Dsp, CAVS_REG_ADSPCS, CAVS_ADSPCS_SPA(cm), CAVS_ADSPCS_SPA(cm));
    if (!NT_SUCCESS(DspPoll(Dsp, CAVS_REG_ADSPCS,
                            CAVS_ADSPCS_CPA(cm), CAVS_ADSPCS_CPA(cm), CAVS_PU_TIMEOUT_US))) {
        Dsp->LastAdspcs = DspRead32(Dsp, CAVS_REG_ADSPCS);
        DBGPRINT("cavs power-up: CPA timeout, ADSPCS=0x%08x", Dsp->LastAdspcs);
        return STATUS_IO_TIMEOUT;
    }

    // 2) take core out of reset, wait for CRST to clear.
    DspUpdateBits(Dsp, CAVS_REG_ADSPCS, CAVS_ADSPCS_CRST(cm), 0);
    if (!NT_SUCCESS(DspPoll(Dsp, CAVS_REG_ADSPCS,
                            CAVS_ADSPCS_CRST(cm), 0, CAVS_RESET_TIMEOUT_US))) {
        Dsp->LastAdspcs = DspRead32(Dsp, CAVS_REG_ADSPCS);
        DBGPRINT("cavs power-up: CRST clear timeout, ADSPCS=0x%08x", Dsp->LastAdspcs);
        return STATUS_IO_TIMEOUT;
    }

    // 3) unstall (run) the core.
    DspUpdateBits(Dsp, CAVS_REG_ADSPCS, CAVS_ADSPCS_CSTALL(cm), 0);

    // 4) verify: CPA set, CRST and CSTALL clear.
    ULONG cs = DspRead32(Dsp, CAVS_REG_ADSPCS);
    Dsp->LastAdspcs = cs;
    if ((cs & CAVS_ADSPCS_CPA(cm)) != CAVS_ADSPCS_CPA(cm) ||
        (cs & (CAVS_ADSPCS_CRST(cm) | CAVS_ADSPCS_CSTALL(cm))) != 0) {
        DBGPRINT("cavs power-up: core0 not enabled, ADSPCS=0x%08x", cs);
        return STATUS_UNSUCCESSFUL;
    }

    DBGPRINT("cavs core0 powered up (%s), ADSPCS=0x%08x", Dsp->Platform->Name, cs);
    return STATUS_SUCCESS;
}

// Poll the firmware status register (SRAM base) for (val & mask) == want, ms scale.
static NTSTATUS
FwStatusPollMs(_In_ PCSSST_DSP Dsp, _In_ ULONG Want, _In_ ULONG TimeoutMs)
{
    const ULONG off = Dsp->Platform->SramBase;   // FW status reg = SRAM base + 0
    for (ULONG ms = 0; ; ms++) {
        if ((DspRead32(Dsp, off) & CAVS_FW_STS_MASK) == Want) {
            return STATUS_SUCCESS;
        }
        if (ms >= TimeoutMs) {
            return STATUS_IO_TIMEOUT;
        }
        LARGE_INTEGER d; d.QuadPart = -10000;     // 1 ms
        KeDelayExecutionThread(KernelMode, FALSE, &d);
    }
}

// Load and boot the base firmware (core 0 must already be powered up):
//   CL-DMA prepare -> enable IPC ints -> wait ROM init -> stream fw -> wait fw run.
static NTSTATUS
Cavs15_LoadBaseFirmware(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();

    PVOID fw = NULL;
    ULONG fwSize = 0;
    NTSTATUS status = CsSstReadFirmware(Dsp->Platform->BaseFirmware, &fw, &fwSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    // Strip an optional extended-manifest header ("$AE1") before transfer.
    const UCHAR* data = (const UCHAR*)fw;
    ULONG size = fwSize;
    if (size >= 8 && *(const ULONG*)data == CAVS_EXT_MANIFEST_MAGIC) {
        ULONG extLen = *(const ULONG*)(data + 4);
        if (extLen < size) {
            data += extLen;
            size -= extLen;
            DBGPRINT("stripped extended manifest: %lu bytes", extLen);
        }
    }

    status = CsSstCldmaPrepare(Dsp, size);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cldma prepare failed 0x%08x", status);
        goto cleanup_fw;
    }

    // Enable IPC + CL-DMA interrupt sources (DSP expects these even if we poll).
    DspUpdateBits(Dsp, CAVS_REG_ADSPIC,
                  CAVS_ADSPIC_IPC | CAVS_ADSPIC_CLDMA,
                  CAVS_ADSPIC_IPC | CAVS_ADSPIC_CLDMA);
    DspUpdateBits(Dsp, CAVS_REG_HIPCCTL,
                  CAVS_HIPCCTL_IPCTBIE | CAVS_HIPCCTL_IPCIDIE,
                  CAVS_HIPCCTL_IPCTBIE | CAVS_HIPCCTL_IPCIDIE);

    // Wait for the boot ROM to report it is initialized and ready for firmware.
    status = FwStatusPollMs(Dsp, CAVS_FW_STS_FW_INIT, CAVS_ROM_INIT_TIMEOUT_MS);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("ROM init timeout, FW_STATUS=0x%08x", DspRead32(Dsp, Dsp->Platform->SramBase));
        goto cleanup_cldma;
    }
    DBGPRINT("ROM initialized, streaming firmware (%lu bytes)", size);

    // Stream the firmware, then wait for the base firmware to start running.
    status = CsSstCldmaTransfer(Dsp, data, size);
    if (!NT_SUCCESS(status)) {
        goto cleanup_cldma;
    }
    status = FwStatusPollMs(Dsp, CAVS_FW_STS_RFW_START, CAVS_BASEFW_TIMEOUT_MS);
    CsSstCldmaStop(Dsp);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("base firmware boot timeout, FW_STATUS=0x%08x",
                 DspRead32(Dsp, Dsp->Platform->SramBase));
        goto cleanup_cldma;
    }

    DBGPRINT("base firmware running (%s); waiting for FW_READY IPC", Dsp->Platform->Name);

    // The DSP posts a FW_READY notification once the base firmware is up. We poll
    // for it (no ISR yet). RFW_START in FW_STATUS already indicates the firmware is
    // running, so a missed FW_READY (poll-mode race) is a warning, not a failure.
    {
        NTSTATUS fr = Dsp->InterruptActive
            ? CsSstIpcWaitFwReadyEvent(Dsp, CAVS_IPC_BOOT_TIMEOUT_MS)
            : CsSstIpcWaitFwReady(Dsp, CAVS_IPC_BOOT_TIMEOUT_MS);
        DBGPRINT("FW_READY (%s) -> 0x%08x", Dsp->InterruptActive ? "irq" : "poll", fr);
        // RFW_START already confirms the firmware is running, so a missed FW_READY
        // is logged, not fatal.
    }
    status = STATUS_SUCCESS;

cleanup_cldma:
    CsSstCldmaCleanup(Dsp);   // free staging buffers (fw now resident in the DSP)
cleanup_fw:
    CsSstFreeFirmware(fw);
    return status;
}

static NTSTATUS
Cavs15_PowerDown(_In_ PCSSST_DSP Dsp)
{
    const ULONG cm = CAVS_DSP_CORE0_MASK;
    // Put core into reset + stall, then drop power-active and wait for CPA clear.
    DspUpdateBits(Dsp, CAVS_REG_ADSPCS,
                  CAVS_ADSPCS_CRST(cm) | CAVS_ADSPCS_CSTALL(cm),
                  CAVS_ADSPCS_CRST(cm) | CAVS_ADSPCS_CSTALL(cm));
    DspUpdateBits(Dsp, CAVS_REG_ADSPCS, CAVS_ADSPCS_SPA(cm), 0);
    return DspPoll(Dsp, CAVS_REG_ADSPCS, CAVS_ADSPCS_CPA(cm), 0, CAVS_PU_TIMEOUT_US);
}

static const CSSST_DSP_OPS CsSstCavs15Ops =
{
    "cavs1.5",
    Cavs15_PowerUp,
    Cavs15_LoadBaseFirmware,
    Cavs15_PowerDown,
};

//============================================================================
// cAVS 1.8 backend (Cannon Lake / Comet Lake, CNL family)
//============================================================================
// The ADSPCS power-up bit layout is shared with cAVS 1.5, but the boot ROM needs
// a two-step core bring-up (power up to stalled, write the purge request, then
// unstall) and the base firmware is pulled over a real HD-Audio output DMA stream
// (dsp/hda_stream.cpp) instead of the dedicated CL-DMA. See dsp/cavs18_regs.h.

// Power up core 0 but leave it stalled (SPA->CPA, clear CRST; CSTALL stays set).
static NTSTATUS
Cavs18_PowerUpStalled(_In_ PCSSST_DSP Dsp)
{
    const ULONG cm = CAVS_DSP_CORE0_MASK;

    DspUpdateBits(Dsp, CAVS_REG_ADSPCS, CAVS_ADSPCS_SPA(cm), CAVS_ADSPCS_SPA(cm));
    if (!NT_SUCCESS(DspPoll(Dsp, CAVS_REG_ADSPCS,
                            CAVS_ADSPCS_CPA(cm), CAVS_ADSPCS_CPA(cm), CAVS_PU_TIMEOUT_US))) {
        Dsp->LastAdspcs = DspRead32(Dsp, CAVS_REG_ADSPCS);
        DBGPRINT("cavs18 power-up: CPA timeout, ADSPCS=0x%08x", Dsp->LastAdspcs);
        return STATUS_IO_TIMEOUT;
    }
    DspUpdateBits(Dsp, CAVS_REG_ADSPCS, CAVS_ADSPCS_CRST(cm), 0);
    if (!NT_SUCCESS(DspPoll(Dsp, CAVS_REG_ADSPCS,
                            CAVS_ADSPCS_CRST(cm), 0, CAVS_RESET_TIMEOUT_US))) {
        Dsp->LastAdspcs = DspRead32(Dsp, CAVS_REG_ADSPCS);
        DBGPRINT("cavs18 power-up: CRST clear timeout, ADSPCS=0x%08x", Dsp->LastAdspcs);
        return STATUS_IO_TIMEOUT;
    }
    Dsp->LastAdspcs = DspRead32(Dsp, CAVS_REG_ADSPCS);
    return STATUS_SUCCESS;   // core powered, out of reset, still stalled
}

// Unstall (run) core 0.
static VOID
Cavs18_StartCore(_In_ PCSSST_DSP Dsp)
{
    DspUpdateBits(Dsp, CAVS_REG_ADSPCS, CAVS_ADSPCS_CSTALL(CAVS_DSP_CORE0_MASK), 0);
}

// HDMI/DP audio (cAVS 1.8 + 2.0, after the topology replay): bring up the display-audio codec
// on HD-Audio link 0 and look for a connected sink (results in the diag registry). Gated Hdmi
// (default 1). Under HdmiLock: on a resume re-init the presence watcher is already running. The
// sink may have changed while the DSP was down, so the watcher re-announces it.
static VOID
DspHdmiBringUp(_In_ PCSSST_DSP Dsp)
{
    if (CsSstDiagReadDword(L"Hdmi", 1) == 0) { return; }
    CsSstHdmiLock(Dsp);
    NTSTATUS hs = CsSstHdmiCodecInit(Dsp);
    if (NT_SUCCESS(hs)) {
        (VOID)CsSstHdmiSense(Dsp);
        Dsp->HdmiPresenceSig = MAXULONG64;
    }
    CsSstHdmiUnlock(Dsp);
    // HdmiInit: init status. At boot the codec often does not answer yet
    // (STATUS_NOT_SUPPORTED); the presence watcher then retries the init.
    ULONG hi = (ULONG)hs;
    CsSstPublishMemDump(L"HdmiInit", &hi, 1);
}

// Load and boot the base firmware on cAVS 1.8:
//   read/strip fw -> HDA controller init -> code-loader prepare+copy ->
//   core power-up (stalled) -> purge request -> unstall -> wait purge ack ->
//   wait ROM init -> run DMA stream -> wait base fw running.
// Staged via Dsp->BringupStopStage so a first bring-up can stop early and report
// diagnostics; Dsp->BootStage records the furthest step reached.
static NTSTATUS
Cavs18_LoadBaseFirmware(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();

    Dsp->BootStage = 0;
    Dsp->PujSpeakerReady = FALSE;

    if (!Dsp->HdaBarBase) {
        DBGPRINT("cavs18: HDA BAR (BAR0) not mapped - cannot load firmware");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    PVOID fw = NULL;
    ULONG fwSize = 0;
    NTSTATUS status = CsSstReadFirmware(Dsp->Platform->BaseFirmware, &fw, &fwSize);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs18: firmware read failed 0x%08x (%ws)", status, Dsp->Platform->BaseFirmware);
        return status;
    }

    // If this is SOF firmware, parse its "XMan" extended manifest for the IPC
    // mailbox (box) window table before we strip it away.
    CsSstSofParseExtManifest(Dsp, fw, fwSize);

    // Strip an optional extended-manifest header before transfer. Both the AVS
    // ("$AE1") and SOF ("XMan") wrappers share the {magic@0, total_len@4} layout
    // and strip down to the signed "$CPD" CSE image the boot ROM validates.
    const UCHAR* data = (const UCHAR*)fw;
    ULONG size = fwSize;
    if (size >= 8) {
        ULONG magic = *(const ULONG*)data;
        if (magic == CAVS_EXT_MANIFEST_MAGIC || magic == CAVS_SOF_EXT_MANIFEST_MAGIC) {
            ULONG extLen = *(const ULONG*)(data + 4);
            if (extLen < size) {
                data += extLen;
                size -= extLen;
                DBGPRINT("cavs18: stripped %s manifest: %lu bytes",
                         magic == CAVS_SOF_EXT_MANIFEST_MAGIC ? "SOF" : "AVS", extLen);
            }
        }
    }
    Dsp->BootStage = 1;

    // 1) HDA controller out of reset; discover stream + SPB layout.
    status = CsSstHdaControllerInit(Dsp);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs18: HDA controller init failed 0x%08x", status);
        goto cleanup_fw;
    }
    Dsp->BootStage = 2;
    if (Dsp->BringupStopStage == 2) {
        DBGPRINT("cavs18: stop after HDA init (stage 2)");
        status = STATUS_SUCCESS;
        goto cleanup_fw;
    }

    // 2) Program the output stream descriptor and stage the firmware bytes.
    status = CsSstHdaCodeLoaderPrepare(Dsp, size);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs18: code-loader prepare failed 0x%08x", status);
        goto cleanup_fw;
    }
    status = CsSstHdaCodeLoaderCopy(Dsp, data, size);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs18: code-loader copy failed 0x%08x", status);
        goto cleanup_hda;
    }
    Dsp->BootStage = 3;
    if (Dsp->BringupStopStage == 3) {
        DBGPRINT("cavs18: stop after stream prepare (stage 3)");
        status = STATUS_SUCCESS;
        goto cleanup_hda;
    }

    // 3) Known core state, then power up to stalled for the purge handshake.
    (VOID)Cavs15_PowerDown(Dsp);   // best-effort clean slate
    status = Cavs18_PowerUpStalled(Dsp);
    if (!NT_SUCCESS(status)) {
        goto cleanup_core;
    }
    Dsp->BootStage = 4;

    // 4) Purge request: tell the ROM to boot and pull fw from our DMA stream.
    {
        ULONG dmaId = (Dsp->HdaStreamTag > 0) ? (Dsp->HdaStreamTag - 1) : 0;
        DspWrite32(Dsp, CAVS18_REG_HIPCIDR, CAVS18_PURGE_REQUEST(dmaId));
    }

    // 5) Unstall so the ROM runs and consumes the purge request.
    Cavs18_StartCore(Dsp);
    Dsp->LastAdspcs = DspRead32(Dsp, CAVS_REG_ADSPCS);
    Dsp->BootStage = 5;

    // 6) Wait for the purge to be acknowledged (HIPCIDA DONE), then clear it.
    status = DspPollMs(Dsp, CAVS18_REG_HIPCIDA, CAVS18_HIPCIDA_DONE,
                       CAVS18_HIPCIDA_DONE, CAVS18_PURGE_TIMEOUT_MS);
    Dsp->DiagHipcida = DspRead32(Dsp, CAVS18_REG_HIPCIDA);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs18: purge ack timeout, HIPCIDA=0x%08x", Dsp->DiagHipcida);
        goto cleanup_core;
    }
    DspUpdateBits(Dsp, CAVS18_REG_HIPCIDA, CAVS18_HIPCIDA_DONE, CAVS18_HIPCIDA_DONE);
    Dsp->BootStage = 6;

    // Enable the DSP IPC interrupt sources (the firmware handshakes over IPC as it
    // boots). Matches the legacy CNL bring-up; harmless in poll mode.
    DspUpdateBits(Dsp, CAVS_REG_ADSPIC, CAVS_ADSPIC_IPC, CAVS_ADSPIC_IPC);
    DspUpdateBits(Dsp, CAVS18_REG_HIPCCTL,
                  CAVS_HIPCCTL_IPCTBIE | CAVS_HIPCCTL_IPCIDIE,
                  CAVS_HIPCCTL_IPCTBIE | CAVS_HIPCCTL_IPCIDIE);

    // 7) Wait for the boot ROM to report it is initialized.
    status = FwStatusPollMs(Dsp, CAVS18_FW_ROM_INIT, CAVS18_ROM_INIT_TIMEOUT_MS);
    Dsp->DiagRomStatus = DspRead32(Dsp, Dsp->Platform->SramBase);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs18: ROM init timeout, FW_STATUS=0x%08x", Dsp->DiagRomStatus);
        goto cleanup_core;
    }
    DBGPRINT("cavs18: ROM initialized (0x%08x), streaming firmware (%lu bytes)",
             Dsp->DiagRomStatus, size);
    Dsp->BootStage = 7;
    if (Dsp->BringupStopStage == 7) {
        DBGPRINT("cavs18: stop after ROM init (stage 7)");
        status = STATUS_SUCCESS;
        goto cleanup_core;
    }

    // 8) Run the DMA stream; wait for the base firmware to come up.
    CsSstHdaCodeLoaderRun(Dsp, TRUE);
    status = FwStatusPollMs(Dsp, CAVS18_FW_INIT, CAVS18_BASEFW_TIMEOUT_MS);
    Dsp->DiagFwStatus  = DspRead32(Dsp, Dsp->Platform->SramBase);
    Dsp->DiagErrorCode = DspRead32(Dsp, Dsp->Platform->SramBase + 4);
    CsSstHdaCaptureDiag(Dsp);   // SD_LPIB (bytes DMA'd) + SD_CTL/STS
    CsSstHdaCodeLoaderRun(Dsp, FALSE);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs18: base firmware boot timeout, FW_STATUS=0x%08x err=0x%08x lpib=0x%x ctlsts=0x%08x",
                 Dsp->DiagFwStatus, Dsp->DiagErrorCode, Dsp->DiagSdLpib, Dsp->DiagSdCtlSts);
        goto cleanup_core;
    }
    Dsp->BootStage = 8;
    DBGPRINT("cavs18: base firmware running (%s), FW_STATUS=0x%08x", Dsp->Platform->Name, Dsp->DiagFwStatus);
    status = STATUS_SUCCESS;

    // The firmware is now resident in the DSP, so free the code-load DMA buffer and
    // release the HDA stream before the audio path below reuses it. On the success
    // path we must NOT run the failure cleanup (it would tear down the running audio
    // stream), so free the firmware blob and return explicitly after stage 13.
    CsSstHdaCodeLoaderCleanup(Dsp);

    // 9) The firmware is up. If it is SOF firmware it posts an unsolicited boot
    // notification (FW_READY) over the DSP->host IPC - catch it to confirm two-way
    // communication. Non-fatal: FW_ENTERED already means the firmware is running.
    {
        NTSTATUS fr = CsSstSofIpcWaitFwReady(Dsp, 1000);
        if (NT_SUCCESS(fr)) {
            // Pull the firmware version + IPC mailbox (box) table from the outbox.
            CsSstSofIpcReadFwReady(Dsp);
        }
        // We poll the DSP->host IPC (no CNL ISR yet), so keep the target-busy
        // interrupt masked to avoid an unserviced interrupt once we return.
        DspUpdateBits(Dsp, CAVS18_REG_HIPCCTL, CAVS_HIPCCTL_IPCTBIE, 0);
        Dsp->BootStage = 9;
        DBGPRINT("cavs18: FW notification wait -> 0x%08x (primary=0x%08x ext=0x%08x)",
                 fr, Dsp->DiagIpcPrimary, Dsp->DiagIpcExt);

        // 10) Host->DSP IPC round-trip probe: send a read-only PM_CTX_SIZE query
        // and read the reply. Proves the full host-initiated IPC path works.
        if (NT_SUCCESS(fr) && Dsp->SofHostBoxOffset != 0) {
            ULONG msg[2];
            msg[0] = sizeof(msg);                               // sof_ipc_cmd_hdr.size
            msg[1] = SOF_IPC_GLB_PM_MSG | SOF_IPC_PM_CTX_SIZE;  // .cmd
            ULONG rcmd = 0; LONG rerr = 0;
            NTSTATUS ts = CsSstSofIpcSend(Dsp, msg, sizeof(msg), &rcmd, &rerr, 100);
            Dsp->DiagIpcTestStatus   = (ULONG)ts;
            Dsp->DiagIpcTestReplyCmd = rcmd;
            Dsp->DiagIpcTestError    = rerr;
            Dsp->BootStage = 10;
            DBGPRINT("cavs18: IPC round-trip -> status=0x%08x replyCmd=0x%08x error=%d", ts, rcmd, rerr);

            // 10b) Optional SOF firmware DMA trace (debug only; gated off by default).
            // Set HKLM\SOFTWARE\cmlrt5682\TraceEnable=1 to stream the firmware log into a
            // host buffer (published as REG_BINARY "SofTrace" for .ldc decode). Must be set
            // up BEFORE topology load to catch dmic_set_config. When off, SofTraceVa stays
            // NULL and all CsSstSofTracePublish calls no-op.
            if (CsSstDiagReadDword(L"TraceEnable", 0) != 0) {
                (VOID)CsSstSofTraceInit(Dsp);
            }

            // 11) Read the board topology and inventory it (first step of the
            // topology loader). Non-fatal if the .tplg is not present.
            (VOID)CsSstSofTplgParse(Dsp, L"sof-cml-tplg.bin");
            Dsp->BootStage = 11;

            // 12) Replay the offline-generated pipeline-build IPC sequence and
            // check the firmware accepts each message. Non-fatal.
            (VOID)CsSstSofReplay(Dsp, L"sof-cml-pipe.bin");
            Dsp->BootStage = 12;
            CsSstSofTracePublish(Dsp);   // snapshot trace after topology load (dmic_set_config)

            DspHdmiBringUp(Dsp);

            // The pipeline is built; mark it ready for a WaveRT-driven stream. Only the
            // SPEAKER pipeline (first CSSST_SPEAKER_REPLAY_MSGS messages) must have
            // replayed OK - a later pipeline's failure (headset/DMIC) must not disable
            // the working speaker (replay stops at the first failure, so ReplayOk counts
            // consecutive successes from the start).
            Dsp->PlaybackReady = (Dsp->ReplayOk >= CSSST_SPEAKER_REPLAY_MSGS);

            // Optionally run a SILENT headset playback stream (comp 6 -> SSP0) to power
            // SSP0's clock domain toward the RT5682 codec. DISABLED BY DEFAULT: the codec is
            // dark on Windows regardless (never clocks over this path - see rt5682 analysis),
            // and leaving a continuously-running SSP0 HDA DMA stream up prevents the DSP/HDA
            // controller from powering down cleanly at S5 -> the platform hangs at shutdown.
            // Gated behind HeadsetClock (default 0 = off) purely for future experiments.
            if (Dsp->PlaybackReady && CsSstDiagReadDword(L"HeadsetClock", 0) != 0) {
                NTSTATUS hc = CsSstDspHeadsetClockOn(Dsp);
                Dsp->DiagSsp0MclkErr = (LONG)hc;
                // Let the firmware's DMA trace flush the SSP0 trigger/pre_start/mn_set_mclk
                // messages (the ring lags the IPC completion) before snapshotting.
                if (CsSstDiagReadDword(L"TraceEnable", 0) != 0) {
                    LARGE_INTEGER td; td.QuadPart = -10000000;   // 1 s
                    KeDelayExecutionThread(KernelMode, FALSE, &td);
                }
                CsSstSofTracePublish(Dsp);   // snapshot fw log AFTER the SSP0 clock stream
                                             // (captures the SSP0 DAI config/trigger/mclk path)
            }

            // CML headset bring-up: a ONE-SHOT test tone through the SSP0 headset pipe
            // (comp 6). Unlike HeadsetClock above this STOPS cleanly (no persistent stream ->
            // no S5 hang). Gated CmlHeadsetTone (default 0); duration CmlToneMs (default 3000).
            // Re-trigger by restarting the device (disable/enable), not a reboot.
            {
                ULONG toneGate = CsSstDiagReadDword(L"CmlHeadsetTone", 0);
                ULONG hd[3] = { toneGate, (ULONG)Dsp->PlaybackReady, 0x0C0DE000u };
                CsSstPublishMemDump(L"HsHook", hd, 3);   // diag: did this path run? gate/ready values
                if (Dsp->PlaybackReady && toneGate != 0) {
                    ULONG ms = CsSstDiagReadDword(L"CmlToneMs", 3000);
                    if (ms > 10000) { ms = 10000; }
                    (VOID)CsSstDspHeadsetTone(Dsp, ms);
                }
            }

            if (Dsp->PlaybackReady) {
                // Apply the initial speaker PGA gain (unity unless the user already
                // moved the slider). The PGA now has a controllable [0,unity] range,
                // so an explicit SET is needed to leave it at a known level.
                CsSstDspApplySpeakerVolume(Dsp);
            }

            // 13) Optional standalone validation: start a test tone through the built
            // pipeline (cyclic HDA host DMA + PCM_PARAMS + trigger). Skipped when the
            // gate requests pipeline-only (BringupStopStage == 12) so the real WaveRT
            // stream can drive the pipeline instead. Non-fatal.
            if (Dsp->PlaybackReady && Dsp->BringupStopStage != 12) {
                const ULONG periodBytes = 4096;     // 4 bytes/frame -> 1024 frames
                const ULONG numPeriods  = 4;
                NTSTATUS hs = CsSstHdaAudioPrepare(Dsp, periodBytes, numPeriods);
                Dsp->StreamHdaStatus = (ULONG)hs;
                if (NT_SUCCESS(hs)) {
                    Dsp->StreamState = 1;
                    LONG pe = 0, te = 0;
                    (VOID)CsSstSofPcmParams(Dsp, /*CompId*/0, Dsp->HdaStreamTag,
                                            Dsp->HdaFwBufPa.LowPart,
                                            periodBytes * numPeriods / PAGE_SIZE + 1,
                                            periodBytes * numPeriods, periodBytes,
                                            48000, 2, /*S16*/0, 2, 2, /*dir=PLAYBACK*/0, &pe);
                    Dsp->StreamPcmError = pe;
                    if (pe == 0) {
                        Dsp->StreamState = 2;
                        // Start the SSP clocks (as the WaveRT path does): DAI_CONFIG
                        // with the HW_PARAMS stage flag, after PCM_PARAMS.
                        LONG de = 0;
                        (VOID)CsSstSofDaiConfigSsp0(Dsp, CSSST_SOF_DAI_FLAGS_HW_PARAMS, &de);
                        Dsp->StreamDaiError = de;
                        (VOID)CsSstSofTrigger(Dsp, 0, CSSST_SOF_TRIG_START, &te);
                        Dsp->StreamTrigError = te;
                        if (te == 0) {
                            CsSstHdaAudioRun(Dsp, TRUE);   // start the DMA
                            Dsp->StreamState = 3;
                            ULONG base = Dsp->SofStreamBoxOffset + Dsp->SofPosnOffset;
                            // Sample 1 @150 ms.
                            LARGE_INTEGER d; d.QuadPart = -1500000;
                            KeDelayExecutionThread(KernelMode, FALSE, &d);
                            CsSstHdaCaptureDiag(Dsp);   // -> DiagSdLpib
                            Dsp->DiagHostPosn = DspRead32(Dsp, base + 28);
                            Dsp->DiagDaiPosn  = DspRead32(Dsp, base + 36);
                            // Service the DSP->host notification channel (the firmware
                            // blocks on HIPCTDR|BUSY until acknowledged), then re-sample.
                            (VOID)CsSstSofServiceNotify(Dsp);
                            LARGE_INTEGER d3; d3.QuadPart = -2000000;   // 200 ms
                            KeDelayExecutionThread(KernelMode, FALSE, &d3);
                            (VOID)CsSstSofServiceNotify(Dsp);
                            Dsp->DiagHostPosn3 = DspRead32(Dsp, base + 28);
                            Dsp->DiagDaiPosn3  = DspRead32(Dsp, base + 36);
                            Dsp->DiagStreamLpib = Dsp->DiagSdLpib;
                        }
                    }
                }
                DBGPRINT("cavs18: stream start hda=0x%08x pcmErr=%d trigErr=%d state=%lu",
                         Dsp->StreamHdaStatus, Dsp->StreamPcmError, Dsp->StreamTrigError, Dsp->StreamState);
                // Tear the validation stream DOWN. It must NOT be left running: a leftover
                // stream on the speaker pipeline would conflict with the real WaveRT playback
                // the engine later starts. (This whole block only runs when BringupStopStage
                // is set to a debug value; default 12 skips it entirely.)
                if (Dsp->StreamState >= 1) {
                    LONG xe = 0;
                    if (Dsp->StreamState >= 3) { (VOID)CsSstSofTrigger(Dsp, 0, CSSST_SOF_TRIG_STOP, &xe); CsSstHdaAudioRun(Dsp, FALSE); }
                    if (Dsp->StreamState >= 2) {
                        (VOID)CsSstSofDaiConfigSsp0(Dsp, CSSST_SOF_DAI_FLAGS_HW_FREE, &xe);
                        (VOID)CsSstSofTrigger(Dsp, 0, CSSST_SOF_PCM_FREE, &xe);
                    }
                    CsSstHdaCodeLoaderCleanup(Dsp);
                    Dsp->StreamState = 0;
                }
            }
            Dsp->BootStage = 13;
        }
    }

    // Success. The optional validation stream (debug-only, gated off by default) was torn
    // down above; the real audio streams are driven on demand by the WaveRT miniport.
    CsSstFreeFirmware(fw);
    return STATUS_SUCCESS;

cleanup_core:
    if (!NT_SUCCESS(status)) {
        (VOID)Cavs15_PowerDown(Dsp);   // leave the core safe on failure
    }
cleanup_hda:
    CsSstHdaCodeLoaderCleanup(Dsp);     // free DMA buffers on the failure path
cleanup_fw:
    CsSstFreeFirmware(fw);
    return status;
}

static const CSSST_DSP_OPS CsSstCavs18Ops =
{
    "cavs1.8",
    Cavs18_PowerUpStalled,   // power up to stalled; ROM runs only after the purge
    Cavs18_LoadBaseFirmware, // CNL purge boot + HDA output-stream code loader
    Cavs15_PowerDown,        // shared
};

//============================================================================
// cAVS 2.0 (Tiger Lake): DSP bring-up to FW_READY, then topology + pipelines.
//
// TGL drives the DSP through the
// same CNL/cAVS-1.8 HIPC block + HDA-stream "purge boot" firmware loader CML
// already implements, so this boots sof-tgl.ri exactly like Cavs18 does, using
// the CAVS20_* constants (which alias the verified cAVS-1.8 layout, see
// cavs20_regs.h) and the SAME shared HDA/SOF helpers.
//
// It is kept deliberately STANDALONE from Cavs18_LoadBaseFirmware (rather than
// sharing one function) so that a cAVS-2.0 ROM/register difference stays isolated
// from the CML path. The common stages 1-8 could be factored into a shared helper.
//
// Staged via BringupStopStage / BootStage exactly like the CML path.
//============================================================================
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS
Cavs20_LoadBaseFirmware(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();

    Dsp->BootStage = 0;
    Dsp->PujSpeakerReady = FALSE;

    if (!Dsp->HdaBarBase) {
        DBGPRINT("cavs2.0: HDA BAR (BAR0) not mapped - cannot load firmware");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    PVOID fw = NULL;
    ULONG fwSize = 0;
    NTSTATUS status = CsSstReadFirmware(Dsp->Platform->BaseFirmware, &fw, &fwSize);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs2.0: firmware read failed 0x%08x (%ws)", status, Dsp->Platform->BaseFirmware);
        return status;
    }

    // Parse the SOF "XMan" extended manifest (IPC mailbox window table) before
    // stripping it, then strip it to the signed "$CPD" image the boot ROM wants.
    CsSstSofParseExtManifest(Dsp, fw, fwSize);
    const UCHAR* data = (const UCHAR*)fw;
    ULONG size = fwSize;
    if (size >= 8) {
        ULONG magic = *(const ULONG*)data;
        if (magic == CAVS_EXT_MANIFEST_MAGIC || magic == CAVS_SOF_EXT_MANIFEST_MAGIC) {
            ULONG extLen = *(const ULONG*)(data + 4);
            if (extLen < size) {
                data += extLen; size -= extLen;
                DBGPRINT("cavs2.0: stripped %s manifest: %lu bytes",
                         magic == CAVS_SOF_EXT_MANIFEST_MAGIC ? "SOF" : "AVS", extLen);
            }
        }
    }
    Dsp->BootStage = 1;

    // 1) HDA controller out of reset; discover stream + SPB layout.
    status = CsSstHdaControllerInit(Dsp);
    if (!NT_SUCCESS(status)) { DBGPRINT("cavs2.0: HDA init failed 0x%08x", status); goto cleanup_fw; }
    Dsp->BootStage = 2;
    if (Dsp->BringupStopStage == 2) { status = STATUS_SUCCESS; goto cleanup_fw; }

    // 2) Program the output stream descriptor and stage the firmware bytes.
    status = CsSstHdaCodeLoaderPrepare(Dsp, size);
    if (!NT_SUCCESS(status)) { DBGPRINT("cavs2.0: code-loader prepare failed 0x%08x", status); goto cleanup_fw; }
    status = CsSstHdaCodeLoaderCopy(Dsp, data, size);
    if (!NT_SUCCESS(status)) { DBGPRINT("cavs2.0: code-loader copy failed 0x%08x", status); goto cleanup_hda; }
    Dsp->BootStage = 3;
    if (Dsp->BringupStopStage == 3) { status = STATUS_SUCCESS; goto cleanup_hda; }

    // 3) Known core state, then power up to stalled for the purge handshake.
    (VOID)Cavs15_PowerDown(Dsp);
    status = Cavs18_PowerUpStalled(Dsp);     // generic cAVS ADSPCS sequence (shared)
    if (!NT_SUCCESS(status)) { goto cleanup_core; }
    Dsp->BootStage = 4;

    // 4) Purge request: tell the ROM to boot and pull fw from our DMA stream.
    {
        ULONG dmaId = (Dsp->HdaStreamTag > 0) ? (Dsp->HdaStreamTag - 1) : 0;
        DspWrite32(Dsp, CAVS20_REG_HIPCIDR, CAVS20_PURGE_REQUEST(dmaId));
    }

    // 5) Unstall so the ROM runs and consumes the purge request.
    Cavs18_StartCore(Dsp);
    Dsp->LastAdspcs = DspRead32(Dsp, CAVS_REG_ADSPCS);
    Dsp->BootStage = 5;

    // 6) Wait for the purge ack (HIPCIDA DONE), then clear it.
    status = DspPollMs(Dsp, CAVS20_REG_HIPCIDA, CAVS20_HIPCIDA_DONE,
                       CAVS20_HIPCIDA_DONE, CAVS20_PURGE_TIMEOUT_MS);
    Dsp->DiagHipcida = DspRead32(Dsp, CAVS20_REG_HIPCIDA);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs2.0: purge ack timeout, HIPCIDA=0x%08x", Dsp->DiagHipcida);
        goto cleanup_core;
    }
    DspUpdateBits(Dsp, CAVS20_REG_HIPCIDA, CAVS20_HIPCIDA_DONE, CAVS20_HIPCIDA_DONE);
    Dsp->BootStage = 6;

    // Enable the DSP IPC interrupt sources (firmware handshakes over IPC as it boots).
    DspUpdateBits(Dsp, CAVS_REG_ADSPIC, CAVS_ADSPIC_IPC, CAVS_ADSPIC_IPC);
    DspUpdateBits(Dsp, CAVS20_REG_HIPCCTL,
                  CAVS_HIPCCTL_IPCTBIE | CAVS_HIPCCTL_IPCIDIE,
                  CAVS_HIPCCTL_IPCTBIE | CAVS_HIPCCTL_IPCIDIE);

    // 7) Wait for the boot ROM to report it is initialized.
    status = FwStatusPollMs(Dsp, CAVS20_FW_ROM_INIT, CAVS20_ROM_INIT_TIMEOUT_MS);
    Dsp->DiagRomStatus = DspRead32(Dsp, Dsp->Platform->SramBase);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs2.0: ROM init timeout, FW_STATUS=0x%08x (SramBase=0x%x)",
                 Dsp->DiagRomStatus, Dsp->Platform->SramBase);
        goto cleanup_core;
    }
    DBGPRINT("cavs2.0: ROM initialized (0x%08x), streaming firmware (%lu bytes)",
             Dsp->DiagRomStatus, size);
    Dsp->BootStage = 7;
    if (Dsp->BringupStopStage == 7) { status = STATUS_SUCCESS; goto cleanup_core; }

    // 8) Run the DMA stream; wait for the base firmware to come up.
    CsSstHdaCodeLoaderRun(Dsp, TRUE);
    status = FwStatusPollMs(Dsp, CAVS20_FW_INIT, CAVS20_BASEFW_TIMEOUT_MS);
    Dsp->DiagFwStatus  = DspRead32(Dsp, Dsp->Platform->SramBase);
    Dsp->DiagErrorCode = DspRead32(Dsp, Dsp->Platform->SramBase + 4);
    CsSstHdaCaptureDiag(Dsp);
    CsSstHdaCodeLoaderRun(Dsp, FALSE);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("cavs2.0: base firmware boot timeout, FW_STATUS=0x%08x err=0x%08x lpib=0x%x ctlsts=0x%08x",
                 Dsp->DiagFwStatus, Dsp->DiagErrorCode, Dsp->DiagSdLpib, Dsp->DiagSdCtlSts);
        goto cleanup_core;
    }
    Dsp->BootStage = 8;
    DBGPRINT("cavs2.0: base firmware running (%s), FW_STATUS=0x%08x", Dsp->Platform->Name, Dsp->DiagFwStatus);

    // Firmware is resident; free the code-load DMA buffer + release the HDA stream.
    CsSstHdaCodeLoaderCleanup(Dsp);

    // 9) SOF firmware posts an unsolicited FW_READY over DSP->host IPC. Catch it
    //    to confirm two-way communication, then read the version + mailbox table.
    {
        NTSTATUS fr = CsSstSofIpcWaitFwReady(Dsp, 1000);
        if (NT_SUCCESS(fr)) { CsSstSofIpcReadFwReady(Dsp); }
        // We poll the DSP->host IPC (no ISR yet) - keep target-busy masked.
        DspUpdateBits(Dsp, CAVS20_REG_HIPCCTL, CAVS_HIPCCTL_IPCTBIE, 0);
        Dsp->BootStage = 9;
        DBGPRINT("cavs2.0: FW_READY wait -> 0x%08x (primary=0x%08x ext=0x%08x)",
                 fr, Dsp->DiagIpcPrimary, Dsp->DiagIpcExt);

        // 10) Host->DSP IPC round-trip probe (read-only PM_CTX_SIZE). Proves the
        //     full host-initiated IPC path works.
        if (NT_SUCCESS(fr) && Dsp->SofHostBoxOffset != 0) {
            ULONG msg[2];
            msg[0] = sizeof(msg);
            msg[1] = SOF_IPC_GLB_PM_MSG | SOF_IPC_PM_CTX_SIZE;
            ULONG rcmd = 0; LONG rerr = 0;
            NTSTATUS ts = CsSstSofIpcSend(Dsp, msg, sizeof(msg), &rcmd, &rerr, 100);
            Dsp->DiagIpcTestStatus   = (ULONG)ts;
            Dsp->DiagIpcTestReplyCmd = rcmd;
            Dsp->DiagIpcTestError    = rerr;
            Dsp->BootStage = 10;
            DBGPRINT("cavs2.0: IPC round-trip -> status=0x%08x replyCmd=0x%08x error=%d", ts, rcmd, rerr);

            // 11) Inventory the board topology (non-fatal diagnostics).
            // SOF firmware DMA trace (debug): HKLM\SOFTWARE\tglrt5682\TraceEnable=1
            // sets up a host buffer the firmware logs into; CsSstSofTracePublish
            // snapshots it to REG_BINARY "SofTrace" (decode with the SOF sof-tgl.ldc
            // dictionary). Init BEFORE the replay so the pipeline build + streams log.
            if (CsSstDiagReadDword(L"TraceEnable", 0) != 0) {
                (VOID)CsSstSofTraceInit(Dsp);
            }

            if (Dsp->Platform->Platform == CsSstPlatformAdln) {
                status = CsSstSofTplgParse(Dsp, L"sof-adl-rt1019-rt5682.tplg");
                if (NT_SUCCESS(status)) { status = CsSstSofReplay(Dsp, L"puj-io.bin"); }
                Dsp->PlaybackReady = NT_SUCCESS(status) && Dsp->ReplayOk >= PUJ_IO_MESSAGES;
                Dsp->PujSpeakerReady = Dsp->PlaybackReady && Dsp->ReplayCount == PUJ_ALL_MESSAGES &&
                                       Dsp->ReplayOk == PUJ_ALL_MESSAGES;
                if (!Dsp->PlaybackReady) { status = STATUS_DEVICE_CONFIGURATION_ERROR; goto cleanup_core; }
                LONG error = 0;
                ULONG unity[2] = { 0x10000, 0x10000 };
                status = CsSstSofCompSetVolume(Dsp, 17, 2, unity, &error);
                if (!NT_SUCCESS(status) || error) {
                    Dsp->PlaybackReady = FALSE;
                    status = STATUS_DEVICE_CONFIGURATION_ERROR;
                    goto cleanup_core;
                }
                Dsp->BootStage = 12;
                CsSstFreeFirmware(fw);
                return STATUS_SUCCESS;
            }
            (VOID)CsSstSofTplgParse(Dsp, L"sof-tgl-tplg.bin");
            Dsp->BootStage = 11;

            // 12) Replay the offline-generated TGL pipeline-build IPC sequence
            //     and check the firmware accepts each message. The speaker
            //     pipeline is the first CSSST_SPEAKER_REPLAY_MSGS messages; the
            //     SMART_AMP/DSM speaker-protection effect is bypassed.
            (VOID)CsSstSofReplay(Dsp, L"sof-tgl-pipe.bin");
            Dsp->BootStage = 12;
            DspHdmiBringUp(Dsp);

            // Ready for a WaveRT-driven stream once the SPEAKER pipeline built
            // (replay stops at the first failure, so ReplayOk counts consecutive
            // successes from the start). The MAX98373 amps are set up by tglrt5682ctl.
            Dsp->PlaybackReady = (Dsp->ReplayOk >= CSSST_SPEAKER_REPLAY_MSGS);
            if (Dsp->PlaybackReady) {
                CsSstDspApplySpeakerVolume(Dsp);   // leave the PGA at a known level
            }

            // HEADSET H3 experiment: turn on the SSP0 MCLK (DAI_CONFIG with MCLK_ES)
            // so the clock-starved RT5682 register core revives and the codec driver
            // can configure it. Gated: HKLM\SOFTWARE\tglrt5682\HeadsetClock=1, and
            // Ssp0ClksControl=0x40 (MCLK_ES) to actually enable the clock. The SSP0
            // DAI must exist (it's in the replayed TGL pipeline). Harmless to the
            // speaker when off; see the shared-MCLK caveat in CsSstSofDaiSsp0MclkOn.
            if (Dsp->PlaybackReady && CsSstDiagReadDword(L"HeadsetClock", 0) != 0) {
                // Run a silent SSP0 stream: MCLK physically turns on when the DAI
                // streams, and MCLK_ES keeps it on after. Just the DAI_CONFIG alone
                // does not start the clock.
                NTSTATUS mc = CsSstDspHeadsetClockOn(Dsp);
                Dsp->DiagSsp0MclkErr = (LONG)mc;
            }
        }
    }

    if (Dsp->Platform->Platform == CsSstPlatformAdln) {
        status = STATUS_DEVICE_NOT_READY;
        goto cleanup_core;
    }
    CsSstFreeFirmware(fw);
    return STATUS_SUCCESS;

cleanup_core:
    if (!NT_SUCCESS(status)) { (VOID)Cavs15_PowerDown(Dsp); }
cleanup_hda:
    CsSstHdaCodeLoaderCleanup(Dsp);
cleanup_fw:
    CsSstFreeFirmware(fw);
    return status;
}

static const CSSST_DSP_OPS CsSstCavs20Ops =
{
    "cavs2.0",
    Cavs18_PowerUpStalled,   // generic cAVS ADSPCS power-up (shared)
    Cavs20_LoadBaseFirmware, // CNL-family purge boot of sof-tgl.ri -> FW_READY
    Cavs15_PowerDown,        // shared
};

//============================================================================
// Platforms. Only Comet Lake and Tiger Lake are supported (the INFs bind only those).
//============================================================================
static const CSSST_PLATFORM_DESC g_Platforms[] =
{
    //              dev     name           firmware               cores sram_base             sram_win               ops
    // Skylake / Kaby Lake / Apollo Lake (cAVS 1.5): original reference implementation,
    // superseded - not bound by any INF and not validated.
    { CsSstPlatformSkl, 0x9D70, "Skylake",     L"dsp_basefw_kbl.bin", 2, CAVS_SKL_SRAM_BASE, CAVS_SKL_SRAM_WINDOW_SZ, &CsSstCavs15Ops },
    { CsSstPlatformKbl, 0x9D71, "Kaby Lake",   L"dsp_basefw_kbl.bin", 2, CAVS_SKL_SRAM_BASE, CAVS_SKL_SRAM_WINDOW_SZ, &CsSstCavs15Ops },
    { CsSstPlatformApl, 0x5A98, "Apollo Lake", L"dsp_basefw_bxt.bin", 2, CAVS_APL_SRAM_BASE, CAVS_APL_SRAM_WINDOW_SZ, &CsSstCavs15Ops },
    // Comet Lake (cAVS 1.8). FW status window is at the APL-style SRAM base
    // (0x80000); firmware loads over an HDA output stream (see Cavs18 backend).
    { CsSstPlatformCml, 0x02C8, "Comet Lake",  L"dsp_basefw_cnl.bin", 2, CAVS18_SRAM0_BASE, CAVS18_SRAM_WINDOW_SZ, &CsSstCavs18Ops },
    // Tiger Lake-LP (cAVS 2.0). Same CNL IPC + HDA-stream purge-boot family as
    // CML (cavs20_regs.h).
#ifdef CSSST_BUILD_PUJ
    { CsSstPlatformAdln, 0x54C8, "Alder Lake-N", L"puj-adln.ri", 4,
      CAVS20_SRAM0_BASE, CAVS20_SRAM_WINDOW_SZ, &CsSstCavs20Ops },
#endif
    { CsSstPlatformTgl, 0xA0C8, "Tiger Lake",  L"dsp_basefw_tgl.bin", CAVS20_NUM_CORES, CAVS20_SRAM0_BASE, CAVS20_SRAM_WINDOW_SZ, &CsSstCavs20Ops },
};

const CSSST_PLATFORM_DESC*
CsSstFindPlatform(_In_ USHORT DeviceId)
{
    for (ULONG i = 0; i < SIZEOF_ARRAY(g_Platforms); i++) {
        if (g_Platforms[i].DeviceId == DeviceId) {
            return &g_Platforms[i];
        }
    }
    return NULL;
}

NTSTATUS
CsSstDspCreate(
    _In_ PVOID Adapter,
    _In_ const CSSST_PLATFORM_DESC* Platform,
    _In_ PVOID BarBase,
    _In_ ULONG BarLength,
    _In_opt_ PVOID HdaBarBase,
    _In_ ULONG HdaBarLength,
    _Outptr_ PCSSST_DSP* OutDsp)
{
    *OutDsp = NULL;

    PCSSST_DSP dsp = (PCSSST_DSP)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(CSSST_DSP), CSSST_POOLTAG);
    if (!dsp) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    dsp->Adapter      = Adapter;
    dsp->Platform     = Platform;
    dsp->BarBase      = BarBase;
    dsp->BarLength    = BarLength;
    dsp->HdaBarBase   = HdaBarBase;
    dsp->HdaBarLength = HdaBarLength;
    KeInitializeMutex(&dsp->FirmwareLock, 0);
    KeInitializeMutex(&dsp->CapLock, 0);
    KeInitializeMutex(&dsp->HdmiLock, 0);
    KeInitializeSpinLock(&dsp->CapDataLock);
    dsp->SpeakerGainQ16[0] = 0x10000;   // default to unity (0 dB) - pool is zeroed
    dsp->SpeakerGainQ16[1] = 0x10000;
#ifdef CSSST_BUILD_PUJ
    // Fixed -6 dB headroom, including clients using exclusive mode that bypass
    // the Windows software volume. Set this before enabling the physical amp.
    dsp->SpeakerGainQ16[0] = dsp->SpeakerGainQ16[1] = 32846;
#endif
    dsp->HeadsetGainQ16[0] = 0x10000;   // headset PGA default unity (0 dB)
    dsp->HeadsetGainQ16[1] = 0x10000;
    dsp->HdmiGainQ16[0]    = 0x10000;   // HDMI PGA default unity (0 dB)
    dsp->HdmiGainQ16[1]    = 0x10000;
    dsp->CapGainRef       = 24;         // DMIC gain at 0 dB (slider 100%); refreshed from registry
    dsp->CapGainQ16        = 24u << 16;  // effective Q.16 capture gain at full volume (CapVolDb=0, zeroed)

    DBGPRINT("DSP created: %s, DSP-BAR=%p len=0x%x HDA-BAR=%p len=0x%x, fw=%ws, ops=%s",
             Platform->Name, BarBase, BarLength, HdaBarBase, HdaBarLength,
             Platform->BaseFirmware, Platform->Ops->Name);

    *OutDsp = dsp;
    return STATUS_SUCCESS;
}

//============================================================================
// Speaker volume: Windows volume node (KS dB) -> SOF PGA gain (COMP_SET_VALUE).
//============================================================================
// index 0 = -96 dB ... index 96 = 0 dB; gain in Q.16 (0x10000 = unity/0 dB)
static const ULONG g_DbToGainQ16[97] = {
    1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 4, 4, 5, 5, 6,
    7, 7, 8, 9, 10, 12, 13, 15,
    16, 18, 21, 23, 26, 29, 33, 37,
    41, 46, 52, 58, 66, 74, 83, 93,
    104, 117, 131, 147, 165, 185, 207, 233,
    261, 293, 328, 369, 414, 464, 521, 584,
    655, 735, 825, 926, 1039, 1165, 1308, 1467,
    1646, 1847, 2072, 2325, 2609, 2927, 3285, 3685,
    4135, 4640, 5206, 5841, 6554, 7353, 8250, 9257,
    10387, 11654, 13076, 14672, 16462, 18471, 20724, 23253,
    26090, 29274, 32846, 36854, 41350, 46396, 52057, 58409,
    65536,
};

// Convert a KS volume level (1/65536 dB) to a linear Q.16 gain via g_DbToGainQ16.
static ULONG CsSstKsDbToGainQ16(LONG ksDb)
{
    // Round to the nearest whole dB (the node advertises a 1 dB stepping delta).
    LONG db;
    if (ksDb >= 0) { db = (ksDb + 32768) / 65536; }
    else           { db = -(((-ksDb) + 32768) / 65536); }
    if (db > 0)   { db = 0; }
    if (db < -96) { db = -96; }
    return g_DbToGainQ16[db + 96];
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstDspApplySpeakerVolume(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->PlaybackReady) { return; }
    LONG ve = 0;
    (VOID)CsSstSofCompSetVolume(Dsp, CSSST_SPEAKER_VOL_COMPID, 2, Dsp->SpeakerGainQ16, &ve);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspSetSpeakerVolume(_In_ PCSSST_DSP Dsp, _In_reads_(NumCh) const LONG* KsDbPerCh,
                         _In_ ULONG NumCh, _In_ BOOLEAN Muted)
{
    PAGED_CODE();
    if (!Dsp) { return STATUS_DEVICE_NOT_READY; }
    for (ULONG i = 0; i < 2; i++) {
        LONG ks = (NumCh == 1) ? KsDbPerCh[0] : ((i < NumCh) ? KsDbPerCh[i] : KsDbPerCh[0]);
        Dsp->SpeakerGainQ16[i] = Muted ? 0 : CsSstKsDbToGainQ16(ks);
    }
    CsSstPublishMemDump(L"Vol", Dsp->SpeakerGainQ16, 2);   // confirm the handler fired
    if (!Dsp->PlaybackReady) { return STATUS_SUCCESS; }   // stored; applied at bring-up
    LONG ve = 0;
    NTSTATUS st = CsSstSofCompSetVolume(Dsp, CSSST_SPEAKER_VOL_COMPID, 2, Dsp->SpeakerGainQ16, &ve);
    return (NT_SUCCESS(st) && ve == 0) ? STATUS_SUCCESS : (NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstDspApplyHeadsetVolume(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->PlaybackReady) { return; }
    LONG ve = 0;
    (VOID)CsSstSofCompSetVolume(Dsp, CSSST_HEADSET_VOL_COMPID, 2, Dsp->HeadsetGainQ16, &ve);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspSetHdmiVolume(_In_ PCSSST_DSP Dsp, _In_reads_(NumCh) const LONG* KsDbPerCh,
                      _In_ ULONG NumCh, _In_ BOOLEAN Muted)
{
    PAGED_CODE();
    if (!Dsp) { return STATUS_DEVICE_NOT_READY; }
    for (ULONG i = 0; i < 2; i++) {
        LONG ks = (NumCh == 1) ? KsDbPerCh[0] : ((i < NumCh) ? KsDbPerCh[i] : KsDbPerCh[0]);
        Dsp->HdmiGainQ16[i] = Muted ? 0 : CsSstKsDbToGainQ16(ks);
    }
    // Stored; applied by the next HDMI stream start (the pipeline's PGA only runs with a stream).
    if (!Dsp->PlaybackReady || !Dsp->HdmiStreamActive) { return STATUS_SUCCESS; }
    LONG ve = 0;
    NTSTATUS st = CsSstSofCompSetVolume(Dsp, CSSST_HDMI_VOL_COMPID, 2, Dsp->HdmiGainQ16, &ve);
    return (NT_SUCCESS(st) && ve == 0) ? STATUS_SUCCESS : (NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspSetHeadsetVolume(_In_ PCSSST_DSP Dsp, _In_reads_(NumCh) const LONG* KsDbPerCh,
                         _In_ ULONG NumCh, _In_ BOOLEAN Muted)
{
    PAGED_CODE();
    if (!Dsp) { return STATUS_DEVICE_NOT_READY; }
    for (ULONG i = 0; i < 2; i++) {
        LONG ks = (NumCh == 1) ? KsDbPerCh[0] : ((i < NumCh) ? KsDbPerCh[i] : KsDbPerCh[0]);
        Dsp->HeadsetGainQ16[i] = Muted ? 0 : CsSstKsDbToGainQ16(ks);
    }
    CsSstPublishMemDump(L"HsVol", Dsp->HeadsetGainQ16, 2);
    // Only drive the comp while the headset stream is the active render route; otherwise
    // just store it (applied on the next headset stream start).
    if (!Dsp->PlaybackReady || !Dsp->StreamActive || !Dsp->StreamIsHeadset) { return STATUS_SUCCESS; }
    LONG ve = 0;
    NTSTATUS st = CsSstSofCompSetVolume(Dsp, CSSST_HEADSET_VOL_COMPID, 2, Dsp->HeadsetGainQ16, &ve);
    return (NT_SUCCESS(st) && ve == 0) ? STATUS_SUCCESS : (NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st);
}

//============================================================================
// Mic capture volume: Windows mic volume node (KS dB) -> DMIC digital gain.
//============================================================================
// Fold the current volume-node dB level into the effective Q.16 capture gain:
// CapGainRef is the integer gain at 0 dB (slider 100%); the dB level scales it 0..1 via
// the same dB->linear table the speaker PGA uses. At 0 dB the result is CapGainRef<<16,
// i.e. identical math to the old fixed integer gain. The reduce reads CapGainQ16.
static VOID CsSstDspRecomputeCapGain(_In_ PCSSST_DSP Dsp)
{
    ULONG factorQ16 = CsSstKsDbToGainQ16(Dsp->CapVolDb);   // 1..65536 (0 dB = 65536)
    Dsp->CapGainQ16 = (ULONG)((ULONGLONG)Dsp->CapGainRef * factorQ16);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstDspSetCaptureVolume(_In_ PCSSST_DSP Dsp, _In_ LONG KsDb, _In_ BOOLEAN Muted,
                         _In_ BOOLEAN HeadsetMic)
{
    if (!Dsp) { return; }
    const ULONG ep = HeadsetMic ? 1 : 0;
    Dsp->CapVolDbEp[ep] = KsDb;
    Dsp->CapMutedEp[ep] = Muted;
    // Plain word writes read by the reduce at DISPATCH; a torn read is at worst one
    // stale sample, so no lock is needed (the reduce re-reads every frame).
    if (Dsp->CaptureActive && Dsp->CaptureIsHeadsetMic == HeadsetMic) {
        Dsp->CapVolDb = KsDb;
        Dsp->CapMuted = Muted;
        CsSstDspRecomputeCapGain(Dsp);
    }
}

// Ensure the DSP is powered and running before a stream. On cold boot the audio
// device idles into a low-power state: the DSP firmware/state is lost and its MMIO
// reads 0xFFFFFFFF. A warm reboot/device-cycle masks it (fresh bring-up). This
// detects the dead DSP and, if the PCI function itself is still reachable (HDA BAR0
// readable), re-runs the bring-up (power-up + firmware load + pipeline replay) so the
// stream can start. If the whole function is in D3 (HDA GCAP == 0xFFFF) we can't
// recover from the miniport and report it (would need PortCls power management).
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS
EnsureReadyLocked(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp || !Dsp->Platform || !Dsp->Platform->Ops) { return STATUS_DEVICE_NOT_READY; }
    // Alive = firmware window readable AND not marked for re-init. CsSstDspSuspend clears
    // PlaybackReady to force the re-init; with the controller left in reset (S0-idle quiesce)
    // the window does not read 0xFFFFFFFF, so the read alone would skip it.
    ULONG fw = CsSstDspRead32(Dsp, Dsp->Platform->SramBase);
    if (fw != 0xFFFFFFFF && Dsp->PlaybackReady) { return STATUS_SUCCESS; }

    // CsSstDspIdleQuiesceController leaves the HDA controller in reset; bring it out first
    // (Linux order: init chip, then DSP cores) - in reset the GCAP probe below is not reliable.
    // A PCI function that is really in D3 reads GCTL as all-ones, so this is skipped then.
    if ((CsSstHdaRead32(Dsp, HDA_REG_GCTL) & HDA_GCTL_RESET) == 0) {
        (VOID)CsSstHdaControllerInit(Dsp);
    }

    // DSP MMIO is dead. Probe the HDA BAR0 (a different BAR) to tell a powered-down
    // DSP core (recoverable here) from a fully suspended PCI function (not).
    USHORT gcap = CsSstHdaRead16(Dsp, 0x00 /*HDA_REG_GCAP*/);
    Dsp->DiagReinitGcap = gcap;
    if (gcap == 0xFFFF) {
        Dsp->DiagReinitStatus = (ULONG)STATUS_DEVICE_POWERED_OFF;
        CsSstPwrEvent(5 /*DSP_REINIT*/, Dsp->DiagReinitCount, (ULONG)STATUS_DEVICE_POWERED_OFF);
        return STATUS_DEVICE_POWERED_OFF;              // PCI function in D3
    }

    // Function reachable, DSP core/firmware gone: re-run the full bring-up.
    Dsp->DiagReinitCount++;
    Dsp->PlaybackReady = FALSE;
    NTSTATUS pu = Dsp->Platform->Ops->PowerUp(Dsp);
    NTSTATUS st = NT_SUCCESS(pu) ? Dsp->Platform->Ops->LoadBaseFirmware(Dsp) : pu;
    Dsp->DiagReinitStatus = (ULONG)st;
    if (Dsp->Platform->Platform != CsSstPlatformAdln) {
        Dsp->PlaybackReady = (Dsp->ReplayOk >= CSSST_SPEAKER_REPLAY_MSGS);
    }
    if (Dsp->PlaybackReady) { Dsp->ReinitPending = FALSE; }
    CsSstPwrEvent(5 /*DSP_REINIT*/, Dsp->DiagReinitCount, (ULONG)st);
    if (Dsp->PlaybackReady && Dsp->Platform->Platform != CsSstPlatformAdln) { CsSstDspApplySpeakerVolume(Dsp); }
    {
        ULONG ri[4] = { Dsp->DiagReinitCount, Dsp->DiagReinitGcap,
                        Dsp->DiagReinitStatus, (ULONG)Dsp->PlaybackReady };
        CsSstPublishMemDump(L"RI", ri, 4);
    }
    return Dsp->PlaybackReady ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspEnsureReady(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp) { return STATUS_DEVICE_NOT_READY; }
    KeWaitForSingleObject(&Dsp->FirmwareLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = EnsureReadyLocked(Dsp);
    KeReleaseMutex(&Dsp->FirmwareLock, FALSE);
    return status;
}

// Prepare the DSP for system sleep (D3). See the header: leaving the ADSP running across S3
// hangs the firmware's resume. Stop any active stream, then put the DSP cores into reset and
// power the ADSP down (Platform->Ops->PowerDown = Cavs15_PowerDown: CRST+CSTALL, drop SPA,
// bounded poll - it cannot hang). Mark the DSP not-ready so the next D0 entry re-boots it.
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspSuspend(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp || !Dsp->Platform || !Dsp->Platform->Ops) { return STATUS_DEVICE_NOT_READY; }
    if (Dsp->StreamActive)  { CsSstDspStreamStop(Dsp); }
    if (Dsp->CaptureActive) { CsSstDspCaptureStop(Dsp); }
    if (Dsp->HdmiStreamActive) { CsSstDspHdmiStop(Dsp); }
    Dsp->PlaybackReady = FALSE;                 // force the D0-resume re-init (also pauses the HDMI watcher)
    NTSTATUS st = STATUS_SUCCESS;
    // Quiesce the DSP IPC interrupt sources before killing the firmware (as Linux SOF's
    // hda_dsp_ipc_int_disable does on suspend). Left enabled, the D3 power-down left the device
    // woken back to D0 ~130 ms later in Modern Standby, every ~2.2 s with a ~1 s firmware
    // reload each time (Kled, 2026-10-28). The firmware boot re-enables them. Gated
    // DspSuspendQuiesce (default 1).
    if (Dsp->BarBase && CsSstDiagReadDword(L"DspSuspendQuiesce", 1) != 0) {
        const ULONG hipcctl = (Dsp->Platform->Ops == &CsSstCavs15Ops) ? CAVS_REG_HIPCCTL
                                                                      : CAVS18_REG_HIPCCTL;
        DspUpdateBits(Dsp, hipcctl, CAVS_HIPCCTL_IPCTBIE | CAVS_HIPCCTL_IPCIDIE, 0);
        DspUpdateBits(Dsp, CAVS_REG_ADSPIC, CAVS_ADSPIC_IPC, 0);
    }
    if (Dsp->Platform->Ops->PowerDown && Dsp->BarBase) {
        st = Dsp->Platform->Ops->PowerDown(Dsp);   // ADSP cores -> reset, clean for S3
    }
    { ULONG sv = (ULONG)st; CsSstPublishMemDump(L"Suspend", &sv, 1); }
    return st;
}

// After CsSstDspSuspend, for a D3 with the system still in S0 (Modern Standby idle): shut the
// HD-Audio controller side down too, as Linux SOF's hda_dsp_suspend does - unlink the DSP
// processing pipe, controller interrupts and wake-enable off, clear latched codec status, and
// put the controller into reset. Our power-down alone left the device woken back to D0
// ~130 ms later (even with the DSP IPC interrupts off). The firmware reload on the next D0
// runs CsSstHdaControllerInit, which takes the controller out of reset again. Publishes the
// registers as found (SusRegs) to identify the wake source. PASSIVE_LEVEL.
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstDspIdleQuiesceController(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp || !Dsp->HdaBarBase) { return; }
    ULONG regs[6] = {
        CsSstHdaRead16(Dsp, HDA_REG_WAKEEN), CsSstHdaRead16(Dsp, HDA_REG_STATESTS),
        CsSstHdaRead32(Dsp, HDA_REG_INTCTL), CsSstHdaRead32(Dsp, 0x24 /*INTSTS*/),
        Dsp->HdaPpBase ? CsSstHdaRead32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL) : 0,
        CsSstHdaRead32(Dsp, HDA_REG_GCTL) };
    CsSstPublishMemDump(L"SusRegs", regs, 6);   // WAKEEN, STATESTS, INTCTL, INTSTS, PPCTL, GCTL
    if (Dsp->HdaPpBase) {
        CsSstHdaUpdateBits32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL,
                             HDA_PP_PPCTL_GPROCEN | HDA_PP_PPCTL_PIE, 0);
    }
    CsSstHdaWrite32(Dsp, HDA_REG_INTCTL, 0);
    CsSstHdaWrite16(Dsp, HDA_REG_WAKEEN, 0);
    CsSstHdaWrite16(Dsp, HDA_REG_STATESTS, 0x7FFF);   // write-1-to-clear
    CsSstHdaUpdateBits32(Dsp, HDA_REG_GCTL, HDA_GCTL_RESET, 0);
    for (ULONG i = 0; i < 1000 && (CsSstHdaRead32(Dsp, HDA_REG_GCTL) & HDA_GCTL_RESET) != 0; i++) {
        KeStallExecutionProcessor(10);
    }
    CsSstPwrEvent(7 /*CTRL_QUIESCED*/, regs[0] | (regs[1] << 16), regs[3]);
}

// Dump the cAVS MN clock-divider block (DSP BAR, MN_BASE=0x78C00) for both MCLK ids
// and both SSP BCLK ports. Comparing this between the working speaker (SSP1) and the
// headset (SSP0) tells us whether the firmware programs MN for a triggered DAI at all,
// and validates the host-visible offset. Fields: MDIVCTRL, MDIVR0, MDIVR1,
// SSP0 BCLK M, SSP0 BCLK N, SSP1 BCLK M, SSP1 BCLK N.
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID CsSstDspDumpMn(_In_ PCSSST_DSP Dsp, _In_ PCWSTR Prefix)
{
    ULONG mn[7] = {
        CsSstDspRead32(Dsp, 0x78C00),   // MDIVCTRL (bit0/1=MCLK id0/1 en, [17:16]=src)
        CsSstDspRead32(Dsp, 0x78C80),   // MDIVR(0)  MCLK id0 ratio (0xFFF=/1)
        CsSstDspRead32(Dsp, 0x78C84),   // MDIVR(1)  MCLK id1 ratio
        CsSstDspRead32(Dsp, 0x78D00),   // MDIV_M_VAL(0) SSP0 BCLK M
        CsSstDspRead32(Dsp, 0x78D04),   // MDIV_N_VAL(0) SSP0 BCLK N
        CsSstDspRead32(Dsp, 0x78D08),   // MDIV_M_VAL(1) SSP1 BCLK M
        CsSstDspRead32(Dsp, 0x78D0C),   // MDIV_N_VAL(1) SSP1 BCLK N
    };
    CsSstPublishMemDump(Prefix, mn, 7);
}

// Output-DMA buffer position for the active playback stream (0 if none). GetPosition
// reports this real position instead of a wall-clock estimate - the estimate drifts from
// the DSP's actual consumption and the engine then writes over not-yet-read data,
// garbling playback intermittently. The host output LPIB is reliable (it is also the
// playback liveness signal). Safe at DISPATCH (plain MMIO read).
_IRQL_requires_max_(DISPATCH_LEVEL)
ULONG
CsSstDspPlaybackLpib(_In_ PCSSST_DSP Dsp)
{
    if (!Dsp || !Dsp->StreamActive || Dsp->HdaStreamBase == 0) { return 0; }
    return CsSstHdaRead32(Dsp, Dsp->HdaStreamBase + HDA_SD_LPIB);
}

// CML RT5682 lockstep handshake (gated CmlLockstep): with the SSP0 DAI already clocking, raise
// LockGo and wait for the cmlrt5682ctl's LockDone (~45-105 ms) so the codec is powered before
// audio flows - Linux's order (DAI active, then codec power-up). Mode is the stub's LockFull:
// 1 = full playback power-up + PLL select, 2 = capture-only power-up (HP amp untouched),
// 0 = none (mic opened during headphone playback). The mic path follows LockMic, which the
// caller sets. Publishes {LockGo, LockDone, waited ms (0 = timed out), Mode} as Diag.
static VOID
CsSstDspCmlCodecLockstep(_In_ PCSSST_DSP Dsp, _In_ ULONG Mode, _In_ PCWSTR Diag)
{
    UNREFERENCED_PARAMETER(Dsp);
    if (CsSstDiagReadDword(L"CmlLockstep", 1) == 0) { return; }
    CsSstWriteCtlKey(L"LockFull", Mode);
    CsSstWriteCtlKey(L"LockDone", 0);
    ULONG go = CsSstReadCtlKey(L"LockGo", 0) + 1; if (go == 0) { go = 1; }
    CsSstWriteCtlKey(L"LockGo", go);
    ULONG waited = 0, done = 0;
    for (ULONG i = 0; i < 100; i++) {   // up to 500 ms
        LARGE_INTEGER d; d.QuadPart = -5LL * 1000 * 10;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        done = CsSstReadCtlKey(L"LockDone", 0);
        if (done != 0) { waited = (i + 1) * 5; break; }
    }
    ULONG lk[4] = { go, done, waited, Mode };
    CsSstPublishMemDump(Diag, lk, 4);
}

// Headset-mic capture host comp_id for this platform's topology (see sst_dsp.h).
static ULONG
CsSstHeadsetMicCompId(_In_ PCSSST_DSP Dsp)
{
    return (Dsp->Platform && (Dsp->Platform->Platform == CsSstPlatformTgl || Dsp->Platform->Platform == CsSstPlatformAdln))
        ? CSSST_HEADSET_MIC_COMPID_TGL : CSSST_HEADSET_MIC_COMPID_CML;
}

//============================================================================
// WaveRT-driven playback stream (PASSIVE_LEVEL; WaveRT SetState is passive).
//============================================================================
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspStreamStart(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                    _In_ ULONG PeriodBytes, _In_ ULONG Rate, _In_ ULONG Channels, _In_ ULONG Bits,
                    _In_ BOOLEAN ToHeadset)
{
    PAGED_CODE();
    // ReinitPending: the DSP was powered down in Modern Standby; CsSstDspEnsureReady below
    // re-initializes it on this first stream start instead of in the D0 power callback.
    if (!Dsp || (!Dsp->PlaybackReady && !Dsp->ReinitPending)) { return STATUS_DEVICE_NOT_READY; }
    if (!Mdl || BufBytes == 0 || PeriodBytes == 0 || Channels == 0) { return STATUS_INVALID_PARAMETER; }

    // Recover the DSP if it was powered down while idle (cold-boot symptom: MMIO reads
    // 0xFFFFFFFF). Re-runs the bring-up so the stream can start. No-op if already alive.
    NTSTATUS rr = CsSstDspEnsureReady(Dsp);
    if (!NT_SUCCESS(rr)) {
        ULONG ss[8] = { 0, (ULONG)rr, Dsp->DiagReinitGcap, Dsp->DiagReinitStatus,
                        Dsp->DiagReinitCount, 0, 0, 0 };
        CsSstPublishMemDump(L"SS", ss, 8);
        return rr;
    }

    if (Dsp->Platform->Platform == CsSstPlatformAdln && !ToHeadset && !Dsp->PujSpeakerReady) {
        return STATUS_DEVICE_NOT_READY;
    }
    // Host stream format -> SOF frame_fmt + HDA bits field.
    ULONG containerBytes, validBytes, frameFmt; USHORT hdaBits;
    switch (Bits) {
    case 16: containerBytes = 2; validBytes = 2; frameFmt = 0; hdaBits = 0x10; break; // S16_LE
    case 24: containerBytes = 4; validBytes = 3; frameFmt = 1; hdaBits = 0x40; break; // S24_4LE
    case 32: containerBytes = 4; validBytes = 4; frameFmt = 2; hdaBits = 0x40; break; // S32_LE
    default: return STATUS_NOT_SUPPORTED;
    }
    // HDA SD_FORMAT rate field (base 48k/44.1k with mult/div for common rates).
    USHORT base = 0, mult = 0, div = 0;
    switch (Rate) {
    case 48000: break;
    case 96000:  mult = 1; break;
    case 192000: mult = 3; break;
    case 24000:  div = 1; break;
    case 16000:  div = 2; break;
    case 44100:  base = 1; break;
    case 88200:  base = 1; mult = 1; break;
    default: break;   // default to the 48 kHz base field
    }
    USHORT sdFmt = (USHORT)((base << 14) | (mult << 11) | (div << 8) | hdaBits | ((Channels - 1) & 0xF));

    if (Dsp->StreamActive) { CsSstDspStreamStop(Dsp); }

    // Diagnostic: FW status at stream-start time (is the DSP still alive/responsive on
    // this path, esp. after a cold boot where only warm reboots were working).
    ULONG fwNow = CsSstDspRead32(Dsp, Dsp->Platform->SramBase);

    NTSTATUS st = CsSstHdaAudioPrepareMdl(Dsp, Mdl, BufBytes, PeriodBytes, sdFmt);
    if (!NT_SUCCESS(st)) {
        ULONG ss[8] = { 1, (ULONG)st, 0, 0, fwNow, Rate, Channels, Bits };
        CsSstPublishMemDump(L"SS", ss, 8);
        return st;
    }

    // SOF PCM_PARAMS takes the host-buffer PAGE TABLE address (built in
    // CsSstHdaAudioPrepareMdl), NOT the raw audio buffer - the firmware reads it to
    // program its host DMA gateway.
    ULONG pages = Dsp->HdaPageCount;

    // Per-stream route: the Headphones endpoint's render stream goes to the SSP0 headset
    // pipeline (comp 6 -> RT5682); the Speaker endpoint goes to the SSP1 speaker (comp 0).
    // ToHeadset is decided by the WaveRT layer from the stream's endpoint. The legacy
    // StreamToHeadset=1 registry flag still forces the headset route (manual override for
    // bring-up/debug). TGL only. The choice is remembered for CsSstDspStreamStop.
    BOOLEAN isTgl = (Dsp->Platform && Dsp->Platform->Platform == CsSstPlatformTgl);
    // Headset route now allowed on CML too (was isTgl-only): lets the CML headset use the
    // SAME proven RtStream DAI path as the working speaker, to drive the SSP0 DAI copier.
    // Speaker streams arrive with ToHeadset=FALSE so they are unaffected.
    BOOLEAN toHeadset = (ToHeadset || CsSstDiagReadDword(L"StreamToHeadset", 0) != 0);
    Dsp->StreamIsHeadset = toHeadset;
    CsSstPwrEvent(1 /*RENDER_START*/, toHeadset ? 1u : 0u, Dsp->DiagReinitCount);
    ULONG hostComp = toHeadset ? CSSST_HEADSET_HOST_COMPID : 0;

    LONG pe = 0;
    st = CsSstSofPcmParams(Dsp, hostComp, Dsp->HdaStreamTag,
                           Dsp->HdaPageTablePa.LowPart, pages, BufBytes,
                           PeriodBytes, Rate, Channels, frameFmt, validBytes, containerBytes,
                           /*dir=PLAYBACK*/0, &pe);
    Dsp->StreamPcmError = pe;
    if (!NT_SUCCESS(st) || pe != 0) {
        ULONG ss[8] = { 2, (ULONG)st, (ULONG)pe, 0, fwNow, Rate, Channels, Bits };
        CsSstPublishMemDump(L"SS", ss, 8);
        CsSstHdaCodeLoaderCleanup(Dsp);
        return NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st;
    }

    // Start the SSP clocks: DAI_CONFIG with the HW_PARAMS stage flag (after PCM_PARAMS;
    // the reverse order stops the host copier from consuming). Without this the DAI
    // stays configured-but-stopped and the pipeline never drains. The speaker SSP
    // params differ per platform: CML = SSP1/MAX98357A (I2S, bclk 2.304M, 2x24-bit);
    // TGL = SSP1/MAX98373 TDM (DSP_B, bclk 12.288M, 8x32-bit). Must match the config
    // in the replayed topology blob or the codec gets a wrong-clocked/garbled stream.
    LONG de = 0;
    if (Dsp->Platform->Platform == CsSstPlatformAdln) {
        UCHAR config[sizeof(PujSpeakerConfig)];
        RtlCopyMemory(config, toHeadset ? PujHeadsetConfig : PujSpeakerConfig, sizeof(config));
        config[19] = CSSST_SOF_DAI_FLAGS_HW_PARAMS;
        st = CsSstSofIpcSend(Dsp, config, sizeof(config), NULL, &de, 300);
        if (!NT_SUCCESS(st) || de) {
            (VOID)CsSstSofTrigger(Dsp, hostComp, CSSST_SOF_PCM_FREE, NULL);
            CsSstHdaCodeLoaderCleanup(Dsp);
            return NT_SUCCESS(st) ? STATUS_DEVICE_CONFIGURATION_ERROR : st;
        }
    } else if (toHeadset)  { (VOID)CsSstSofDaiSsp0MclkOn(Dsp, &de); }          // SSP0 -> RT5682
    else if (isTgl) { (VOID)CsSstSofDaiConfigSsp1Tgl(Dsp, CSSST_SOF_DAI_FLAGS_HW_PARAMS, &de); }
    else            { (VOID)CsSstSofDaiConfigSsp0(Dsp, CSSST_SOF_DAI_FLAGS_HW_PARAMS, &de); }
    Dsp->StreamDaiError = de;

    // Per-stream amp power. CML: drive the MAX98357A SD_MODE GPIO (speaker streams only).
    // TGL: the MAX98373 smart amps are configured/enabled over I2C by the tglrt5682ctl driver,
    // not a GPIO, so don't poke the (CML-specific) GPIO pad here.
    if (Dsp->Platform->Platform == CsSstPlatformCml && !toHeadset) { CsSstAmpSetGpio(TRUE); }

    // Start the host HDA DMA BEFORE triggering the DSP pipeline. For playback the
    // host gateway must already be delivering data when the firmware's host copier
    // runs its first period; triggering first makes the pipeline underrun at start
    // and it never recovers (host_posn stays 0 even once data arrives).
    CsSstHdaAudioRun(Dsp, TRUE);

    LONG te = 0;
    st = CsSstSofTrigger(Dsp, hostComp, CSSST_SOF_TRIG_START, &te);
    Dsp->StreamTrigError = te;
    if (!NT_SUCCESS(st) || te != 0) {
        ULONG ss[8] = { 4, (ULONG)st, (ULONG)te, (ULONG)de, fwNow, Rate, Channels, Bits };
        CsSstPublishMemDump(L"SS", ss, 8);
        CsSstHdaAudioRun(Dsp, FALSE);
        CsSstAmpSetGpio(FALSE);              // amp off on failed start
        CsSstHdaCodeLoaderCleanup(Dsp);
        return NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st;
    }
    {
        ULONG ss[8] = { 5, 0, (ULONG)te, (ULONG)de, fwNow, Rate, Channels, Bits };
        CsSstPublishMemDump(L"SS", ss, 8);   // success marker
    }
    // CML headset: the RT5682 power-up runs in the stub, synchronized to the stream start.
    if (toHeadset && Dsp->Platform->Platform == CsSstPlatformCml) { CsSstDspCmlCodecLockstep(Dsp, 1, L"RtLock"); }
    Dsp->StreamActive = TRUE;
#ifdef CSSST_BUILD_PUJ
    if (!toHeadset) {
        LONG volumeError = 0;
        st = CsSstSofCompSetVolume(Dsp, CSSST_SPEAKER_VOL_COMPID, 2, Dsp->SpeakerGainQ16, &volumeError);
        if (NT_SUCCESS(st) && !volumeError) { st = PujAmpPower(TRUE); }
        if (!NT_SUCCESS(st) || volumeError) {
            CsSstDspStreamStop(Dsp);
            return NT_SUCCESS(st) ? STATUS_DEVICE_CONFIGURATION_ERROR : st;
        }
    }
#endif
    Dsp->DiagStreamRate     = Rate;
    Dsp->DiagStreamChBits   = (Channels << 16) | (Bits & 0xFFFF);
    Dsp->DiagStreamFrameFmt = frameFmt;

    // Set the pipeline PGA gain. The SOF volume comp defaults to its minimum (muted)
    // until an explicit COMP_SET_VALUE, so each endpoint must set its own PGA. Speaker
    // = comp 1, headset = comp 7 - each gets the user's current volume-slider gain.
    if (toHeadset) {
        CsSstDspApplyHeadsetVolume(Dsp);
    }
#ifndef CSSST_BUILD_PUJ
    else {
        CsSstDspApplySpeakerVolume(Dsp);
    }
#endif

    // The stream is live now (PCM_PARAMS + DAI config + host DMA running + pipeline
    // triggered). Kick the DSP->host notify channel once; the normal IPC/timer path
    // services it continuously thereafter.
    // NB: a ~620ms block of liveness/position diagnostics - four KeDelay waits plus
    // repeated CsSstSofServiceNotify + IPC-doorbell reads - used to run here in the
    // SetState(RUN) thread. Besides stalling RUN, that extra notify servicing raced the
    // live IPC notification channel and intermittently corrupted playback on rapid
    // replays (~1 in 3). Removed; do NOT reintroduce blocking/IPC work on this path.
    (VOID)CsSstSofServiceNotify(Dsp);

    // Headset-debug: does the host DMA advance? (Is data flowing host -> comp 6?)
    // Sample the HDA output-stream LPIB, wait, sample again. Also optionally snapshot
    // the firmware DMA trace. Gated on the headset route (a debug flag). Non-production.
    // Gated on TraceEnable so production headset start has NO added latency (the 300 ms
    // settle + LPIB sampling + trace publish are debug-only).
    if (toHeadset && CsSstDiagReadDword(L"TraceEnable", 0) != 0) {
        ULONG lp1 = CsSstDspPlaybackLpib(Dsp);
        LARGE_INTEGER td; td.QuadPart = -3000000;   // 300 ms
        KeDelayExecutionThread(KernelMode, FALSE, &td);
        (VOID)CsSstSofServiceNotify(Dsp);
        ULONG lp2 = CsSstDspPlaybackLpib(Dsp);
        ULONG hs[4] = { lp1, lp2, (lp2 != lp1) ? 1u : 0u, BufBytes };
        CsSstPublishMemDump(L"HsLpib", hs, 4);   // lpib1, lpib2, advancing?, bufsize
        CsSstSofTracePublish(Dsp);
    }
    DBGPRINT("dsp stream start: rate=%lu ch=%lu bits=%lu sd=0x%04x daiErr=%d trig=%d",
             Rate, Channels, Bits, sdFmt, de, te);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstDspStreamStop(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->StreamActive) { return; }
    BOOLEAN isTgl = (Dsp->Platform && Dsp->Platform->Platform == CsSstPlatformTgl);
    // Tear down the same route the stream was started on (remembered at start) - not the
    // live registry flag, which could have changed under us mid-stream.
    BOOLEAN toHeadset = Dsp->StreamIsHeadset;
    ULONG hostComp = toHeadset ? CSSST_HEADSET_HOST_COMPID : 0;
#ifdef CSSST_BUILD_PUJ
    if (!toHeadset) { (VOID)PujAmpPower(FALSE); }
#endif
    CsSstPwrEvent(2 /*RENDER_STOP*/, toHeadset ? 1u : 0u, Dsp->DiagReinitCount);
    // NOTE: a slight click remains at playback end on the headset - it is the SSP0/DAC
    // disengage transient (a PGA fade-to-0 before teardown did NOT remove it, confirming
    // it is not data/level-driven). The real fix is codec pmdown-style keep-alive (don't
    // tear the DAC down between streams); deferred - the click is very faint.
    LONG te = 0;
    (VOID)CsSstSofTrigger(Dsp, hostComp, CSSST_SOF_TRIG_STOP, &te);
    CsSstHdaAudioRun(Dsp, FALSE);                                         // stop host DMA
    LONG de = 0;
    if (toHeadset) { (VOID)CsSstSofDaiSsp0MclkOn(Dsp, &de); }   // SSP0 (headset); MCLK-on config reused
    else if (isTgl){
        // Ssp1KeepClocks (default 1): keep the SSP1 clocks running between streams (no HW_FREE);
        // with Ssp1ClksControl BCLK_ES they never stop, so the speaker amps don't click.
        if (CsSstDiagReadDword(L"Ssp1KeepClocks", 1) == 0) {
            (VOID)CsSstSofDaiConfigSsp1Tgl(Dsp, CSSST_SOF_DAI_FLAGS_HW_FREE, &de);
        }
    }
    else if (Dsp->Platform->Platform == CsSstPlatformAdln) {
        UCHAR config[sizeof(PujSpeakerConfig)];
        RtlCopyMemory(config, PujSpeakerConfig, sizeof(config));
        config[19] = CSSST_SOF_DAI_FLAGS_HW_FREE;
        (VOID)CsSstSofIpcSend(Dsp, config, sizeof(config), NULL, &de, 300);
    } else { (VOID)CsSstSofDaiConfigSsp0(Dsp, CSSST_SOF_DAI_FLAGS_HW_FREE, &de); } // stop SSP clocks
    // Free the PCM on the DSP so the next PCM_PARAMS is accepted. Without this only
    // the first stream after a bring-up is audible; restarts replay PCM_PARAMS onto a
    // still-active PCM and the pipeline never drains (silent).
    LONG fe = 0;
    (VOID)CsSstSofTrigger(Dsp, hostComp, CSSST_SOF_PCM_FREE, &fe);
    Dsp->StreamPcmFreeError = fe;
    CsSstHdaCodeLoaderCleanup(Dsp);   // frees the BDL (the WaveRT data buffer is not ours)
    if (!isTgl) { CsSstAmpSetGpio(FALSE); }   // CML per-stream amp power off; TGL amp = tglrt5682ctl/I2C
    if (toHeadset && Dsp->Platform->Platform == CsSstPlatformCml) { CsSstPublishMclkLive(0); }   // SSP0 MCLK released (CML headset)
    Dsp->StreamActive = FALSE;
    DBGPRINT("dsp stream stop (trigErr=%d pcmFreeErr=%d)", te, fe);
}

//============================================================================
// DMIC capture stream (driven by the WaveRT mic miniport). Mirror of the playback
// path on the capture host comp (12) + HDA input stream + DMIC DAI. No amp/volume.
//============================================================================
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspCaptureStart(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                     _In_ ULONG PeriodBytes, _In_ ULONG Rate, _In_ ULONG Channels, _In_ ULONG Bits,
                     _In_ BOOLEAN HeadsetMic)
{
    PAGED_CODE();
    // ReinitPending: the DSP was powered down in Modern Standby; CsSstDspEnsureReady below
    // re-initializes it on this first stream start instead of in the D0 power callback.
    if (!Dsp || (!Dsp->PlaybackReady && !Dsp->ReinitPending)) { return STATUS_DEVICE_NOT_READY; }
    if (!Mdl || BufBytes == 0 || PeriodBytes == 0 || Channels == 0) { return STATUS_INVALID_PARAMETER; }
    // Capture source: DMIC array (comp 12, 4ch) or RT5682 headset mic on SSP0 (comp 16, 2ch).
    const ULONG capComp = HeadsetMic ? CsSstHeadsetMicCompId(Dsp) : CSSST_DMIC_HOST_COMPID;

    NTSTATUS rr = CsSstDspEnsureReady(Dsp);
    CsSstPwrEvent(3 /*CAPTURE_START*/, HeadsetMic ? 1u : 0u, Dsp->DiagReinitCount);
    if (!NT_SUCCESS(rr)) { return rr; }

    ULONG containerBytes, validBytes, frameFmt; USHORT hdaBits;
    switch (Bits) {
    case 16: containerBytes = 2; validBytes = 2; frameFmt = 0; hdaBits = 0x10; break;
    case 24: containerBytes = 4; validBytes = 3; frameFmt = 1; hdaBits = 0x40; break;
    case 32: containerBytes = 4; validBytes = 4; frameFmt = 2; hdaBits = 0x40; break;
    default: return STATUS_NOT_SUPPORTED;
    }
    USHORT base = 0, mult = 0, div = 0;
    switch (Rate) {
    case 48000: break; case 96000: mult = 1; break; case 16000: div = 2; break;
    case 44100: base = 1; break; default: break;
    }
    // The DMIC DAI always runs 4 channels (2 PDM controllers); the headset mic (SSP0) runs
    // 2. The HDA input DMA targets a PRIVATE buffer at dspCh; the stream timer DPC mixes it
    // down to the WaveRT buffer (CsSstDspCaptureReduce; identity + gain when dspCh==dstCh).
    const ULONG dspCh = (HeadsetMic || Dsp->Platform->Platform == CsSstPlatformAdln) ? 2 : 4;
    USHORT sdFmt = (USHORT)((base << 14) | (mult << 11) | (div << 8) | hdaBits | ((dspCh - 1) & 0xF));

    if (Dsp->CaptureActive) { CsSstDspCaptureStop(Dsp); }

    // Size the private buffer so it holds the same number of frames as the WaveRT buffer,
    // at 4ch instead of the engine's channel count.
    ULONG dstFrameBytes = Channels * containerBytes;          // engine frame (e.g. 2ch*2 = 4)
    ULONG dspFrameBytes = dspCh * containerBytes;             // DSP frame (4ch*2 = 8)
    if (dstFrameBytes == 0 || (BufBytes % dstFrameBytes) != 0) { return STATUS_INVALID_PARAMETER; }
    ULONG frames        = BufBytes / dstFrameBytes;
    ULONG privBytes     = frames * dspFrameBytes;
    ULONG privPeriod    = (PeriodBytes / dstFrameBytes) * dspFrameBytes;
    if (privBytes == 0 || privPeriod == 0) { return STATUS_INVALID_PARAMETER; }

    ULONG allocBytes = (privBytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    PHYSICAL_ADDRESS lo; lo.QuadPart = 0;
    PHYSICAL_ADDRESS hi; hi.QuadPart = 0xFFFFFFFF;
    PHYSICAL_ADDRESS bnd; bnd.QuadPart = 0;
    // NON-CACHED: the HD-A/DSP input DMA may write non-snooped; a cached read would see
    // stale zeros. Non-cached guarantees CPU reads see what the DMA wrote.
    PVOID privVa = MmAllocateContiguousMemorySpecifyCache(allocBytes, lo, hi, bnd, MmNonCached);
    if (!privVa) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(privVa, allocBytes);
    PMDL privMdl = IoAllocateMdl(privVa, allocBytes, FALSE, FALSE, NULL);
    if (!privMdl) { MmFreeContiguousMemorySpecifyCache(privVa, allocBytes, MmNonCached); return STATUS_INSUFFICIENT_RESOURCES; }
    // Build the MDL PFN array manually from the contiguous base PA (guaranteed correct for
    // physically contiguous memory; MmBuildMdlForNonPagedPool is only defined for pool).
    {
        PHYSICAL_ADDRESS basePa = MmGetPhysicalAddress(privVa);
        PFN_NUMBER basePfn = (PFN_NUMBER)((ULONGLONG)basePa.QuadPart >> PAGE_SHIFT);
        PPFN_NUMBER pfns = MmGetMdlPfnArray(privMdl);
        ULONG np = allocBytes / PAGE_SIZE;
        for (ULONG i = 0; i < np; i++) { pfns[i] = basePfn + i; }
        privMdl->MdlFlags |= MDL_PAGES_LOCKED;
    }

    Dsp->CapPrivVa         = privVa;
    Dsp->CapPrivMdl        = privMdl;
    Dsp->CapPrivBytes      = privBytes;
    Dsp->CapDspChannels    = dspCh;
    Dsp->CapDstChannels    = Channels;
    Dsp->CapContainerBytes = containerBytes;
    Dsp->CapReducePos      = 0;
    // DMIC digital capture gain, read once at PASSIVE (the reduce runs at DISPATCH so it can't
    // touch the registry). The SOF DMIC pipeline has no PGA and its s32->s16 host-comp output is
    // ~ -45 dBFS for speech; boost in the reduce. Default 24x: calibrated on-device so that
    // recording and playback match the acoustic source level (~60 dB SPL at equal distance) -
    // effectively the integrated mic's "100%". This is the reference gain at 0 dB (mic
    // slider 100%); the Windows mic volume node scales it down from there (see
    // CsSstDspSetCaptureVolume). Override the reference via registry DmicCaptureGain; clamp 1..256.
    {
        // Headset mic is analog (CBJ boost) so it needs far less digital gain than the DMIC;
        // start near unity and calibrate. DMIC default 24x. Registry-tunable, clamp 1..256.
        ULONG g = HeadsetMic ? CsSstDiagReadDword(L"HeadsetMicGain", 2)
                             : CsSstDiagReadDword(L"DmicCaptureGain", 24);
        if (g < 1) { g = 1; } else if (g > 256) { g = 256; }
        Dsp->CapGainRef = g;
        Dsp->CapVolDb = Dsp->CapVolDbEp[HeadsetMic ? 1 : 0];   // this endpoint's volume/mute nodes
        Dsp->CapMuted = Dsp->CapMutedEp[HeadsetMic ? 1 : 0];
        CsSstDspRecomputeCapGain(Dsp);   // re-fold the endpoint's mic volume-node level onto the new reference
    }
    // The FIRST DMIC capture after boot carries a DC-offset settling transient (the DMIC
    // high-pass filter responding to a power-on step) that decays over ~300ms - audible as a
    // pop and visible as a one-sided spike. It does not recur on later captures (the filter
    // stays settled). Fade it out with a one-time ramp (0->1) over that window on the first
    // capture only; subsequent captures run at full level immediately. Registry DmicFirstRampMs.
    Dsp->CapRampHold = 0;
    if (!HeadsetMic && !Dsp->FirstCaptureDone) {
        ULONG ms = CsSstDiagReadDword(L"DmicFirstRampMs", 300);
        if (ms > 2000) { ms = 2000; }
        Dsp->CapRampTotal = (Rate / 1000) * ms;
        Dsp->CapRampLeft  = Dsp->CapRampTotal;
        Dsp->FirstCaptureDone = TRUE;
    } else if (HeadsetMic) {
        // Headset mic: the RT5682 powers up DURING the first ~110 ms of every capture (lockstep
        // handshake), which lands as a full-scale spike in the first 100 ms (Kled, 2026-10-28).
        // Hold the output at 0 across the power-up, then fade in. HeadsetMicMuteMs/RampMs.
        ULONG holdMs = CsSstDiagReadDword(L"HeadsetMicMuteMs", 150);
        ULONG rampMs = CsSstDiagReadDword(L"HeadsetMicRampMs", 50);
        if (holdMs > 2000) { holdMs = 2000; }
        if (rampMs > 2000) { rampMs = 2000; }
        Dsp->CapRampHold  = (Rate / 1000) * holdMs;
        Dsp->CapRampTotal = (Rate / 1000) * rampMs;
        Dsp->CapRampLeft  = Dsp->CapRampTotal;
    } else {
        Dsp->CapRampLeft = 0;
    }

    NTSTATUS st = CsSstHdaCapturePrepareMdl(Dsp, privMdl, privBytes, privPeriod, sdFmt);
    if (!NT_SUCCESS(st)) {
        IoFreeMdl(privMdl); MmFreeContiguousMemorySpecifyCache(privVa, allocBytes, MmNonCached);
        Dsp->CapPrivMdl = NULL; Dsp->CapPrivVa = NULL;
        return st;
    }

    // Match Linux SOF exactly (verified from a working Mint dmesg on this board): the DMIC
    // DAI is configured ONCE at topology load (in the replayed sof-cml-pipe.bin) and is
    // NOT reconfigured per stream. For DMIC capture Linux sends only PCM_PARAMS then
    // TRIG_START (no DAI_CONFIG at hw_params, no HW_FREE at stop). Our earlier extra
    // HW_PARAMS DAI_CONFIG here left the DMIC not producing PDM (pipeline ran, LPIB 0).
    // Headset mic: ensure SSP0 is clocking (MCLK/BCLK) so the RT5682 ADC produces I2S data.
    // (The DMIC has its own clock and needs none of this.) Idempotent - the firmware keeps
    // the full-duplex SSP0 config from the topology; this turns the clocks on.
    Dsp->CapDaiError = 0;
    if (HeadsetMic) {
        LONG de = 0;
        (VOID)CsSstSofDaiSsp0MclkOn(Dsp, &de);
        Dsp->CapDaiError = de;
        // The RT5682 ADC was powered at codec D0 init, when the SSP0 serial clock was
        // absent; unlike the DAC it will not re-lock on its own. Now that MCLK/BCLK is on,
        // signal the tglrt5682ctl codec driver (which owns the I2C) to re-toggle the ADC so it
        // starts emitting I2S data. Monotonic counter (low 31 bits of the perf counter) so
        // every capture start is a fresh value the codec's poll work item will act on.
        LARGE_INTEGER pc = KeQueryPerformanceCounter(NULL);
        CsSstPublishMicApply((ULONG)(pc.QuadPart & 0x7FFFFFFF) | 1u);
    }
    LONG pe = 0;
    st = CsSstSofPcmParams(Dsp, capComp, Dsp->HdaCapStreamTag,
                           Dsp->HdaCapPageTablePa.LowPart, Dsp->HdaCapPageCount, privBytes,
                           privPeriod, Rate, dspCh, frameFmt, validBytes, containerBytes,
                           /*dir=CAPTURE*/1, &pe);
    Dsp->CapPcmError = pe;
    if (!NT_SUCCESS(st) || pe != 0) {
        CsSstHdaCaptureCleanup(Dsp);
        IoFreeMdl(privMdl); MmFreeContiguousMemorySpecifyCache(privVa, allocBytes, MmNonCached);
        Dsp->CapPrivMdl = NULL; Dsp->CapPrivVa = NULL;
        return NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st;
    }

    // Start the input DMA so it is ready to receive, then trigger the pipeline.
    CsSstHdaCaptureRun(Dsp, TRUE);

    LONG te = 0;
    st = CsSstSofTrigger(Dsp, capComp, CSSST_SOF_TRIG_START, &te);
    Dsp->CapTrigError = te;
    if (!NT_SUCCESS(st) || te != 0) {
        CsSstHdaCaptureRun(Dsp, FALSE);
        CsSstHdaCaptureCleanup(Dsp);
        IoFreeMdl(privMdl); MmFreeContiguousMemorySpecifyCache(privVa, allocBytes, MmNonCached);
        Dsp->CapPrivMdl = NULL; Dsp->CapPrivVa = NULL;
        return NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st;
    }
    Dsp->CapturePolls = Dsp->CaptureMoves = Dsp->CaptureLastLpib = 0;
    Dsp->CaptureActive = TRUE;
    Dsp->CaptureIsHeadsetMic = HeadsetMic;   // remembered for CsSstDspCaptureStop

    // CML headset mic: SSP0 is clocking (MCLK on above, pipeline triggered); have the stub apply
    // the RT5682 mic path: capture-only power-up (no HP amp, no click) unless headphone playback
    // is already running, in which case only the mic path is added.
    if (HeadsetMic && Dsp->Platform->Platform == CsSstPlatformCml) {
        CsSstWriteCtlKey(L"LockMic", 1);
        CsSstDspCmlCodecLockstep(Dsp, (Dsp->StreamActive && Dsp->StreamIsHeadset) ? 0 : 2, L"CapLock");
    }

    // Headset-mic debug: snapshot the fw DMA trace + the capture LPIB a short time after
    // start, to see the SSP0 RX / capture-pipeline flow (why the mic data is zero). Gated.
    if (HeadsetMic && CsSstDiagReadDword(L"TraceEnable", 0) != 0) {
        LARGE_INTEGER td; td.QuadPart = -5000000;   // 500 ms of firmware logging
        KeDelayExecutionThread(KernelMode, FALSE, &td);
        (VOID)CsSstSofServiceNotify(Dsp);
        ULONG lp = CsSstHdaRead32(Dsp, Dsp->HdaCapStreamBase + HDA_SD_LPIB);
        ULONG hm[3] = { lp, Dsp->CapPrivBytes, (ULONG)Dsp->CapDaiError };
        CsSstPublishMemDump(L"HsMic", hm, 3);   // capture LPIB, priv buf size, dai err
        CsSstSofTracePublish(Dsp);
    }

    // Capture is live now (input DMA running, pipeline triggered). Kick the DSP->host
    // notification channel once; the stream-timer DPC services it continuously thereafter.
    // NB: a ~2s liveness poll used to live here while bringing the DMIC up - it blocked
    // SetState(RUN), so recording apps saw a ~2s startup stall. Removed; do NOT reintroduce
    // a blocking wait on this path.
    (VOID)CsSstSofServiceNotify(Dsp);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstDspCaptureStop(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->CaptureActive) { return; }
    const ULONG capComp = Dsp->CaptureIsHeadsetMic ? CsSstHeadsetMicCompId(Dsp) : CSSST_DMIC_HOST_COMPID;
    CsSstPwrEvent(4 /*CAPTURE_STOP*/, Dsp->CaptureIsHeadsetMic ? 1u : 0u, Dsp->DiagReinitCount);
    // Match Linux: TRIG_STOP then PCM_FREE only - no DAI HW_FREE (the DAI config from
    // topology load stays resident, as on Linux).
    LONG te = 0;
    (VOID)CsSstSofTrigger(Dsp, capComp, CSSST_SOF_TRIG_STOP, &te);
    CsSstHdaCaptureRun(Dsp, FALSE);
    LONG fe = 0;
    (VOID)CsSstSofTrigger(Dsp, capComp, CSSST_SOF_PCM_FREE, &fe);
    Dsp->CapPcmFreeError = fe;
    ULONG flow[5] = { Dsp->CapturePolls, Dsp->CaptureMoves, Dsp->CaptureLastLpib,
                      CsSstHdaRead32(Dsp, Dsp->HdaCapStreamBase + HDA_SD_LPIB),
                      (ULONG)Dsp->StreamActive };
    CsSstPublishMemDump(L"CapFlow", flow, RTL_NUMBER_OF(flow));
    CsSstHdaCaptureCleanup(Dsp);
    Dsp->CaptureActive = FALSE;
    if (Dsp->CaptureIsHeadsetMic) { CsSstWriteCtlKey(L"LockMic", 0); }   // CML stub: mic path off at next start
    if (Dsp->CapPrivMdl) { IoFreeMdl(Dsp->CapPrivMdl); Dsp->CapPrivMdl = NULL; }
    if (Dsp->CapPrivVa)  { MmFreeContiguousMemorySpecifyCache(Dsp->CapPrivVa,
                               (Dsp->CapPrivBytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1),
                               MmNonCached); Dsp->CapPrivVa = NULL; }
    Dsp->CapPrivBytes = 0; Dsp->CapReducePos = 0;
    DBGPRINT("dsp capture stop (trigErr=%d pcmFreeErr=%d)", te, fe);
}

// Mix the private 4ch capture buffer down to the WaveRT 2ch buffer, advancing from the
// last reduced offset up to the current input-DMA position (LPIB). The two buffers hold
// the same number of frames, so frame N maps 1:1. Runs in the stream timer DPC
// (DISPATCH_LEVEL): no paging, no blocking. Returns the number of NEW 2ch bytes produced
// this call (0 if no new frames arrived).
_IRQL_requires_max_(DISPATCH_LEVEL)
ULONG
CsSstDspCaptureReduce(_In_ PCSSST_DSP Dsp, _Out_writes_bytes_(DstBytes) PVOID Dst, _In_ ULONG DstBytes)
{
    if (!Dsp || !Dsp->CaptureActive || !Dsp->CapPrivVa || !Dst) { return 0; }
    ULONG srcCh = Dsp->CapDspChannels, dstCh = Dsp->CapDstChannels, cb = Dsp->CapContainerBytes;
    if (srcCh == 0 || dstCh == 0 || cb != 2) { return 0; }   // only s16 supported here
    ULONG privBytes = Dsp->CapPrivBytes;
    ULONG srcFrame = srcCh * cb, dstFrame = dstCh * cb;
    if (privBytes == 0 || srcFrame == 0 || dstFrame == 0) { return 0; }
    ULONG totalFrames = privBytes / srcFrame;
    if (totalFrames == 0 || (DstBytes / dstFrame) < totalFrames) { return 0; }

    // Current DMA write position in the private (4ch) buffer, aligned to a whole frame.
    ULONG lpib = CsSstHdaRead32(Dsp, Dsp->HdaCapStreamBase + HDA_SD_LPIB);
    Dsp->CapturePolls++;
    if (lpib != Dsp->CaptureLastLpib) { Dsp->CaptureMoves++; }
    Dsp->CaptureLastLpib = lpib;
    if (lpib >= privBytes) { lpib %= privBytes; }
    lpib -= (lpib % srcFrame);

    const SHORT* src = (const SHORT*)Dsp->CapPrivVa;
    SHORT* dst = (SHORT*)Dst;
    const ULONGLONG gq16 = Dsp->CapGainQ16;   // effective capture gain, Q.16 (mic volume folded in)
    const BOOLEAN muted = Dsp->CapMuted;      // mic mute node -> emit silence
    ULONG pos = Dsp->CapReducePos % privBytes;
    pos -= (pos % srcFrame);
    ULONG produced = 0;
    // Walk whole 4ch frames from pos up to lpib (wrap-aware); copy the first dstCh
    // channels (mic A + mic B of PDM controller 0) into the matching WaveRT frame,
    // applying the DMIC digital gain with saturation (the pipeline has no PGA).
    while (pos != lpib) {
        ULONG sIdx = pos / cb;                       // interleaved sample index into src
        ULONG dIdx = (pos / srcFrame) * dstCh;       // same frame index in dst
        // Start-of-capture fade: CapRampHold frames at 0, then a Q8 ramp 0..256 rising over
        // CapRampTotal frames.
        LONG rq = 256;
        if (Dsp->CapRampHold > 0) {
            rq = 0;
            Dsp->CapRampHold--;
        } else if (Dsp->CapRampLeft > 0 && Dsp->CapRampTotal > 0) {
            rq = (LONG)(((ULONGLONG)(Dsp->CapRampTotal - Dsp->CapRampLeft) * 256) / Dsp->CapRampTotal);
            Dsp->CapRampLeft--;
        }
        for (ULONG c = 0; c < dstCh; c++) {
            LONGLONG v;
            if (muted) {
                v = 0;
            } else {
                v = ((LONGLONG)src[sIdx + c] * (LONGLONG)gq16) >> 16;   // apply Q.16 gain
                if (rq != 256) { v = (v * rq) >> 8; }                   // first-capture fade
            }
            if (v > 32767) { v = 32767; } else if (v < -32768) { v = -32768; }
            dst[dIdx + c] = (SHORT)v;
        }
        produced++;
        pos += srcFrame;
        if (pos >= privBytes) { pos = 0; }
    }
    Dsp->CapReducePos = pos;
    return produced * dstFrame;
}

// Start a silent, continuously-running playback stream on the HEADSET pipeline (host
// comp 6 -> SSP0) so the DSP actually powers SSP0's clock domain and drives the 24 MHz
// MCLK to the RT5682 codec. A bare DAI_CONFIG(MCLK_AON) was NOT enough (codec stayed
// unclocked / read 0); a running pipeline+trigger is. Content is silence; the point is
// the clock. Left running for the device lifetime. Non-fatal (headset is optional).
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspHeadsetClockOn(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->PlaybackReady) { return STATUS_DEVICE_NOT_READY; }
    if (Dsp->HeadsetClockActive) { return STATUS_SUCCESS; }

    const ULONG bytes = 8192, period = 4096;   // silent 24-bit/2ch/48k buffer
    PHYSICAL_ADDRESS lo; lo.QuadPart = 0;
    PHYSICAL_ADDRESS hi; hi.QuadPart = 0xFFFFFFFF;
    PHYSICAL_ADDRESS bnd; bnd.QuadPart = 0;
    LONG pe = 0, de = 0, te = 0;
    NTSTATUS st;

    PVOID va = MmAllocateContiguousMemorySpecifyCache(bytes, lo, hi, bnd, MmNonCached);
    if (!va) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(va, bytes);
    PMDL mdl = IoAllocateMdl(va, bytes, FALSE, FALSE, NULL);
    if (!mdl) { MmFreeContiguousMemorySpecifyCache(va, bytes, MmNonCached); return STATUS_INSUFFICIENT_RESOURCES; }
    {
        PHYSICAL_ADDRESS basePa = MmGetPhysicalAddress(va);
        PFN_NUMBER basePfn = (PFN_NUMBER)((ULONGLONG)basePa.QuadPart >> PAGE_SHIFT);
        PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
        for (ULONG i = 0; i < bytes / PAGE_SIZE; i++) { pfns[i] = basePfn + i; }
        mdl->MdlFlags |= MDL_PAGES_LOCKED;
    }
    Dsp->HdaHsVa = va; Dsp->HdaHsMdl = mdl; Dsp->HdaHsBytes = bytes;

    // 24-bit (S24_4LE) / 2ch / 48k. HDA format: 32-bit slot (0x40) | (channels-1).
    USHORT sdFmt = (USHORT)(0x40 | ((2 - 1) & 0xF));
    st = CsSstHdaHeadsetPrepare(Dsp, mdl, bytes, period, sdFmt);
    if (NT_SUCCESS(st)) {
        st = CsSstSofPcmParams(Dsp, CSSST_HEADSET_HOST_COMPID, Dsp->HdaHsStreamTag,
                               Dsp->HdaHsPageTablePa.LowPart, Dsp->HdaHsPageCount, bytes, period,
                               48000, 2, /*frameFmt S24_4LE*/1, /*valid*/3, /*container*/4,
                               /*dir=PLAYBACK*/0, &pe);
        Dsp->HsPcmError = pe;
    }
    if (NT_SUCCESS(st) && pe == 0) {
        (VOID)CsSstSofDaiSsp0MclkOn(Dsp, &de);        // SSP0 DAI_CONFIG(HW_PARAMS, MCLK_AON)
        Dsp->HsDaiError = de;
        CsSstHdaHeadsetRun(Dsp, TRUE);
        st = CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_TRIG_START, &te);
        Dsp->HsTrigError = te;
    }

    if (NT_SUCCESS(st) && pe == 0 && te == 0) {
        Dsp->HeadsetClockActive = TRUE;
        // Confirm the SSP0 pipeline actually FLOWS (host DMA advancing => SSP0 clocking).
        ULONG a = CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB);
        LARGE_INTEGER dly; dly.QuadPart = -500000;   // 50 ms
        KeDelayExecutionThread(KernelMode, FALSE, &dly);
        ULONG b = CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB);
        ULONG ctl = CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_CTL);
        ULONG hs[6] = { (ULONG)pe, (ULONG)de, (ULONG)te, Dsp->HdaHsStreamTag,
                        (b >= a) ? (b - a) : (b + bytes - a), ctl };
        CsSstPublishMemDump(L"HsClk", hs, 6);     // pcmErr,daiErr,trigErr,tag,lpibDelta,sdctl
        DBGPRINT("headset clock stream running: comp6 SSP0 tag=%lu lpib %lu->%lu ctl=0x%x",
                 Dsp->HdaHsStreamTag, a, b, ctl);
        // Read the cAVS MN clock-divider block (DSP IP space, MN_BASE=0x78C00) to see
        // whether the firmware actually programmed the SSP MCLK output. For a 24 MHz
        // MCLK on id0: MDIVCTRL bit0 (M_DIV_ENABLE id0) set + source bits[17:16]=0 (XTAL),
        // and MDIVR(0)=0xFFF (divider 1 / bypass). MDIVR!=0xFFF or MDIVCTRL bit0 clear
        // => firmware did NOT enable a 24 MHz MCLK (-> need clks_control=MCLK_ES 0x40).
        CsSstDspDumpMn(Dsp, L"MnHs");    // SSP0 MN snapshot with the headset stream running
        return STATUS_SUCCESS;
    }

    // failure cleanup
    CsSstHdaHeadsetRun(Dsp, FALSE);
    if (Dsp->HdaHsMdl) { IoFreeMdl(Dsp->HdaHsMdl); Dsp->HdaHsMdl = NULL; }
    if (Dsp->HdaHsVa)  { MmFreeContiguousMemorySpecifyCache(Dsp->HdaHsVa, bytes, MmNonCached); Dsp->HdaHsVa = NULL; }
    if (Dsp->HdaHsBdl) { MmFreeContiguousMemory(Dsp->HdaHsBdl); Dsp->HdaHsBdl = NULL; }
    if (Dsp->HdaHsPageTable) { MmFreeContiguousMemory(Dsp->HdaHsPageTable); Dsp->HdaHsPageTable = NULL; }
    { ULONG hs[4] = { (ULONG)pe, (ULONG)de, (ULONG)te, 0xFFFFFFFF };
      CsSstPublishMemDump(L"HsClk", hs, 4); }
    DBGPRINT("headset clock stream FAILED: st=0x%08x pe=%d de=%d te=%d", st, pe, de, te);
    return NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st;
}

// One-shot headset test tone (see header). Mirrors CsSstDspHeadsetClockOn's comp-6 SSP0
// stream setup but fills a square-wave tone, plays for DurationMs, then STOPS + frees - no
// persistent stream (so no S5 shutdown hang). The RT5682 (pre-configured for playback with
// SCLK=PLL1 selected via the stub's CmlPllSelect) clock-starves until this turns on the SSP0
// MCLK, at which point PLL1 locks and the codec outputs the tone to the headphones.
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspHeadsetTone(_In_ PCSSST_DSP Dsp, _In_ ULONG DurationMs)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->PlaybackReady) { return STATUS_DEVICE_NOT_READY; }

    // S24_4LE / 2ch / 48k: 2400 frames (50 ms) holds a whole number of cycles of any multiple
    // of 20 Hz (440 Hz = 22 cycles), and 19200/9600 bytes keep the 128-byte HDA granularity.
    const ULONG frames = 2400, bytes = frames * 8, period = bytes / 2;
    PHYSICAL_ADDRESS lo; lo.QuadPart = 0;
    PHYSICAL_ADDRESS hi; hi.QuadPart = 0xFFFFFFFF;
    PHYSICAL_ADDRESS bnd; bnd.QuadPart = 0;
    LONG pe = 0, de = 0, te = 0, se = 0;
    NTSTATUS st;

    PVOID va = MmAllocateContiguousMemorySpecifyCache(bytes, lo, hi, bnd, MmNonCached);
    if (!va) { return STATUS_INSUFFICIENT_RESOURCES; }
    // Square wave: N whole cycles in 2400 frames => seamless cyclic loop. Frequency =
    // N * 48000 / 2400 = N * 20 Hz. CmlToneHz (default 440) is registry-tunable and is
    // rounded to the nearest 20 Hz for a glitch-free loop. S24_4LE (24-bit sample in a
    // 32-bit LE container), both channels.
    {
        PULONG s = (PULONG)va;                 // 2400 frames * 2 ch
        const LONG AMP = 0x00300000;           // ~ -8 dBFS (24-bit)
        // CmlToneCh channel mask (bit0=Left, bit1=Right); default 3 = both. Lets us test
        // L-only / R-only / both to verify stereo routing.
        ULONG chMask  = CsSstDiagReadDword(L"CmlToneCh", 3);
        ULONG hz      = CsSstDiagReadDword(L"CmlToneHz", 440);
        ULONG cycles  = (hz + 10) / 20;                              // 440 Hz -> 22
        if (cycles == 0 || cycles > frames / 2) { cycles = 22; }
        // CmlTonePhase=1 inverts R (R = -L). A floating headphone return (combo-jack ground
        // switch in the wrong state) cancels an in-phase L=R tone but passes an antiphase one.
        const BOOLEAN anti = (CsSstDiagReadDword(L"CmlTonePhase", 0) != 0);
        for (ULONG f = 0; f < frames; f++) {
            ULONG phase = (f * cycles) % frames;
            LONG val = (phase < frames / 2) ? AMP : -AMP;
            s[f*2 + 0] = (chMask & 1) ? (ULONG)val : 0;                 // L
            s[f*2 + 1] = (chMask & 2) ? (ULONG)(anti ? -val : val) : 0; // R
        }
    }
    PMDL mdl = IoAllocateMdl(va, bytes, FALSE, FALSE, NULL);
    if (!mdl) { MmFreeContiguousMemorySpecifyCache(va, bytes, MmNonCached); return STATUS_INSUFFICIENT_RESOURCES; }
    {
        PHYSICAL_ADDRESS basePa = MmGetPhysicalAddress(va);
        PFN_NUMBER basePfn = (PFN_NUMBER)((ULONGLONG)basePa.QuadPart >> PAGE_SHIFT);
        PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
        for (ULONG i = 0; i < (bytes + PAGE_SIZE - 1) / PAGE_SIZE; i++) { pfns[i] = basePfn + i; }
        mdl->MdlFlags |= MDL_PAGES_LOCKED;
    }
    // Via-stream path (gated CmlToneViaStream): route through the PROVEN RtStream path
    // (CsSstDspStreamStart, ToHeadset=TRUE) - the same mechanism that makes the SSP1 speaker
    // DAI copier run - instead of this one-shot manual sequence. Then read host/dai posn to
    // see if the SSP0 DAI copier finally advances. Uses the MAIN HDA stream (not HdaHs*).
    if (CsSstDiagReadDword(L"CmlToneViaStream", 0) != 0) {
        NTSTATUS sst = CsSstDspStreamStart(Dsp, mdl, bytes, period, 48000, 2, 24, TRUE);
        ULONG hpv = 0, dpv = 0;
        if (NT_SUCCESS(sst)) {
            // Force the headset PGA gain explicitly (StreamStart applies HeadsetGainQ16 which
            // may be 0/muted); use CmlToneGain so the via-stream test is actually audible.
            { LONG ve2 = 0; ULONG g = CsSstDiagReadDword(L"CmlToneGain", 0x10000);
              ULONG gg[2] = { g, g };
              (VOID)CsSstSofCompSetVolume(Dsp, CSSST_HEADSET_VOL_COMPID, 2, gg, &ve2); }
            ULONG pbase = Dsp->SofStreamBoxOffset + Dsp->SofPosnOffset;
            LARGE_INTEGER d; d.QuadPart = -(LONGLONG)DurationMs * 10000;
            KeDelayExecutionThread(KernelMode, FALSE, &d);
            hpv = CsSstDspRead32(Dsp, pbase + 28);
            dpv = CsSstDspRead32(Dsp, pbase + 36);
        }
        CsSstDspStreamStop(Dsp);
        ULONG vs[4] = { (ULONG)sst, hpv, dpv, 0 };
        CsSstPublishMemDump(L"HsVia", vs, 4);   // StreamStart status, host_posn, dai_posn
        if (mdl) { IoFreeMdl(mdl); }
        MmFreeContiguousMemorySpecifyCache(va, bytes, MmNonCached);
        return NT_SUCCESS(sst) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
    }

    Dsp->HdaHsVa = va; Dsp->HdaHsMdl = mdl; Dsp->HdaHsBytes = bytes;

    USHORT sdFmt = (USHORT)(0x40 | ((2 - 1) & 0xF));
    st = CsSstHdaHeadsetPrepare(Dsp, mdl, bytes, period, sdFmt);
    if (NT_SUCCESS(st)) {
        st = CsSstSofPcmParams(Dsp, CSSST_HEADSET_HOST_COMPID, Dsp->HdaHsStreamTag,
                               Dsp->HdaHsPageTablePa.LowPart, Dsp->HdaHsPageCount, bytes, period,
                               48000, 2, /*S24_4LE*/1, /*valid*/3, /*container*/4, /*dir=PLAYBACK*/0, &pe);
    }
    ULONG lpibDelta = 0;
    if (NT_SUCCESS(st) && pe == 0) {
        // Codec/DAI ORDERING (gated). Linux ftrace of a headphone playback shows the SSP0
        // DAI goes ACTIVE (BCLK/LRCK flowing) BEFORE the RT5682 HP power-up (19 codec writes) - so the
        // codec ASRC configures/locks WHILE the I2S clock is present. The ASRC MUST track the incoming
        // I2S to generate the DAC clock; our old order (configure codec BEFORE the DAI exists) is the
        // suspected cause of the silence. CmlTrigFirst=1 replicates Linux: trigger the DAI, THEN power
        // up the codec via the lockstep handshake. CmlLockstep gates the synchronized codec setup.
        const BOOLEAN lockstep  = (CsSstDiagReadDword(L"CmlLockstep", 1) != 0);
        const BOOLEAN trigFirst = (CsSstDiagReadDword(L"CmlTrigFirst", 0) != 0);
        (VOID)CsSstSofDaiSsp0MclkOn(Dsp, &de);            // SSP0 MCLK on (continuous via MCLK_ES)
        ULONG go = 0, done = 0, waited = 0;
        if (lockstep && trigFirst) {
            // LINUX ORDER: DAI first (BCLK flows) -> then codec power-up in lockstep.
            CsSstHdaHeadsetRun(Dsp, TRUE);
            st = CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_TRIG_START, &te);
            CsSstWriteCtlKey(L"LockDone", 0);
            go = CsSstReadCtlKey(L"LockGo", 0) + 1; if (go == 0) { go = 1; }
            CsSstWriteCtlKey(L"LockGo", go);          // codec power-up NOW, while BCLK flows
            for (ULONG i = 0; i < 300; i++) {
                LARGE_INTEGER d; d.QuadPart = -5LL * 1000 * 10;
                KeDelayExecutionThread(KernelMode, FALSE, &d);
                done = CsSstReadCtlKey(L"LockDone", 0);
                if (done != 0) { waited = (i + 1) * 5; break; }
            }
        } else if (lockstep) {
            // ORIGINAL lockstep order: codec power-up + PLL select BEFORE the DAI trigger.
            CsSstWriteCtlKey(L"LockDone", 0);
            go = CsSstReadCtlKey(L"LockGo", 0) + 1; if (go == 0) { go = 1; }
            CsSstWriteCtlKey(L"LockGo", go);
            for (ULONG i = 0; i < 300; i++) {
                LARGE_INTEGER d; d.QuadPart = -5LL * 1000 * 10;
                KeDelayExecutionThread(KernelMode, FALSE, &d);
                done = CsSstReadCtlKey(L"LockDone", 0);
                if (done != 0) { waited = (i + 1) * 5; break; }
            }
            { LARGE_INTEGER s; s.QuadPart = -30LL * 1000 * 10; KeDelayExecutionThread(KernelMode, FALSE, &s); }
            CsSstHdaHeadsetRun(Dsp, TRUE);
            st = CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_TRIG_START, &te);
        } else {
            ULONG settleMs = CsSstDiagReadDword(L"CmlPllSettleMs", 150);
            if (settleMs) { LARGE_INTEGER s; s.QuadPart = -(LONGLONG)settleMs * 10000; KeDelayExecutionThread(KernelMode, FALSE, &s); }
            CsSstHdaHeadsetRun(Dsp, TRUE);
            st = CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_TRIG_START, &te);
        }
        if (lockstep) { ULONG lk[4] = { go, done, waited, CsSstReadCtlKey(L"PollApplies", 0) };
                        CsSstPublishMemDump(L"HsLock", lk, 4); }
        if (NT_SUCCESS(st) && te == 0) {
            // Set the headset PGA gain. The SOF volume comp (comp 7) defaults to MUTED
            // (minimum) until an explicit COMP_SET_VALUE - the RtStream path does this but
            // the one-shot tone didn't, so the pipeline ran (fw-trace-confirmed: ssp_start +
            // comp_copy) yet output SILENCE. Registry-tunable (Q16, 0x10000 = 0 dB).
            { LONG ve = 0; ULONG g = CsSstDiagReadDword(L"CmlToneGain", 0x10000);
              ULONG gains[2] = { g, g };
              (VOID)CsSstSofCompSetVolume(Dsp, CSSST_HEADSET_VOL_COMPID, 2, gains, &ve);
              ULONG vd[4] = { g, (ULONG)ve, 0, 0 }; CsSstPublishMemDump(L"HsVol", vd, 4); }
            ULONG a = CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB);
            // Diagnostics: HDA SD_CTL (bit1 RUN set?), a mid-play LPIB sample, and the MN
            // clock-divider block (does the firmware program the SSP0 BCLK/MCLK?). This tells
            // us WHERE the chain breaks: host DMA (RUN/LPIB) vs SSP0 clock (MN) vs codec.
            ULONG sdctl = CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_CTL);
            // Firmware stream-posn: host_posn (base+28) = DSP consuming the host DMA;
            // dai_posn (base+36) = SSP0 DAI clocking data OUT. If dai_posn advances, the
            // comp6->SSP0 stage IS sending audio to the codec; if only host_posn advances,
            // the DAI stage is the gap. (sof_ipc_stream_posn in the stream box.)
            ULONG pbase = Dsp->SofStreamBoxOffset + Dsp->SofPosnOffset;
            ULONG hp0 = CsSstDspRead32(Dsp, pbase + 28);
            ULONG dp0 = CsSstDspRead32(Dsp, pbase + 36);
            LARGE_INTEGER half; half.QuadPart = -(LONGLONG)(DurationMs/2) * 10000;
            KeDelayExecutionThread(KernelMode, FALSE, &half);
            ULONG mid = CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB);
            CsSstDspDumpMn(Dsp, L"MnTone");   // MDIVCTRL, MDIVR0/1, SSP0 BCLK M/N, SSP1 BCLK M/N
            KeDelayExecutionThread(KernelMode, FALSE, &half);
            ULONG b = CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB);
            ULONG hp1 = CsSstDspRead32(Dsp, pbase + 28);
            ULONG dp1 = CsSstDspRead32(Dsp, pbase + 36);
            lpibDelta = (b >= a) ? (b - a) : (b + bytes - a);
            ULONG d[4] = { sdctl, a, mid, b };
            CsSstPublishMemDump(L"HsDiag", d, 4);   // SD_CTL, lpib@start, lpib@mid, lpib@end
            ULONG pd[4] = { hp0, dp0, hp1, dp1 };
            CsSstPublishMemDump(L"HsPosn", pd, 4);   // host_posn0, dai_posn0, host_posn1, dai_posn1
            // NOTE: this stream-posn box reads 0 for BOTH host_posn and dai_posn even while the
            // HDA host DMA demonstrably advances (HsDiag LPIB wraps) and even after servicing the
            // DSP->host notification - i.e. the posn mailbox offset here is wrong for the headset
            // stream (SofPosnOffset is the MAIN host stream's). So HsPosn is NOT a reliable signal
            // for whether the SSP0 DAI copies; the fw DMA trace (ssp_start/comp_copy) is.
        }
    }
    // Clean one-shot STOP + free (no persistent stream).
    (VOID)CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_TRIG_STOP, &se);
    CsSstHdaHeadsetRun(Dsp, FALSE);
    // Free the PCM so the firmware releases the tag-2 host DMA channel. Without this every
    // later tone's PCM_PARAMS fails -19 ("hda-dmac: no free channel") until the DSP reboots.
    { LONG fe = 0; if (pe == 0) { (VOID)CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_PCM_FREE, &fe); } }
    CsSstPublishMclkLive(0);   // SSP0 MCLK released -> clear the stub's PLL-apply edge
    if (Dsp->HdaHsMdl) { IoFreeMdl(Dsp->HdaHsMdl); Dsp->HdaHsMdl = NULL; }
    if (Dsp->HdaHsVa)  { MmFreeContiguousMemorySpecifyCache(Dsp->HdaHsVa, bytes, MmNonCached); Dsp->HdaHsVa = NULL; }
    if (Dsp->HdaHsBdl) { MmFreeContiguousMemory(Dsp->HdaHsBdl); Dsp->HdaHsBdl = NULL; }
    if (Dsp->HdaHsPageTable) { MmFreeContiguousMemory(Dsp->HdaHsPageTable); Dsp->HdaHsPageTable = NULL; }
    { ULONG hs[5] = { (ULONG)pe, (ULONG)de, (ULONG)te, lpibDelta, (ULONG)se };
      CsSstPublishMemDump(L"HsTone", hs, 5); }   // pcmErr, daiErr, trigErr, lpibDelta, stopErr
    // Snapshot the SOF firmware DMA trace (gated TraceEnable) so we can decode what the
    // SSP0 DAI/pipeline did during the tone (ssp.c/dai.c/copier errors) with sof-cnl.ldc.
    if (CsSstDiagReadDword(L"TraceEnable", 0) != 0) { CsSstSofTracePublish(Dsp); }
    return (pe == 0 && te == 0) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

// Headset-MIC capture test: capture from the RT5682 ADC on SSP0.IN (comp 20) for DurationMs,
// then scan the raw DSP capture buffer for the max |sample|. If maxAbs is non-zero, the
// SSP0<->codec I2S link WORKS (bidirectional) and the codec is clocking -> the playback
// silence is a DAC-output issue. If maxAbs is 0 (pure zeros), the I2S link / codec audio
// clock is dead. Decisive diagnostic for the headset-playback wall. Publishes HsMicRms.
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspHeadsetMicTest(_In_ PCSSST_DSP Dsp, _In_ ULONG DurationMs)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->PlaybackReady) { return STATUS_DEVICE_NOT_READY; }
    const ULONG bytes = 12288, period = 6144;   // 2ch S24_4LE ~= 32 ms
    PHYSICAL_ADDRESS lo; lo.QuadPart = 0;
    PHYSICAL_ADDRESS hi; hi.QuadPart = 0xFFFFFFFF;
    PHYSICAL_ADDRESS bnd; bnd.QuadPart = 0;
    PVOID va = MmAllocateContiguousMemorySpecifyCache(bytes, lo, hi, bnd, MmNonCached);
    if (!va) { return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(va, bytes);
    PMDL mdl = IoAllocateMdl(va, bytes, FALSE, FALSE, NULL);
    if (!mdl) { MmFreeContiguousMemorySpecifyCache(va, bytes, MmNonCached); return STATUS_INSUFFICIENT_RESOURCES; }
    {
        PHYSICAL_ADDRESS basePa = MmGetPhysicalAddress(va);
        PFN_NUMBER basePfn = (PFN_NUMBER)((ULONGLONG)basePa.QuadPart >> PAGE_SHIFT);
        PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
        for (ULONG i = 0; i < bytes / PAGE_SIZE; i++) { pfns[i] = basePfn + i; }
        mdl->MdlFlags |= MDL_PAGES_LOCKED;
    }
    NTSTATUS st = CsSstDspCaptureStart(Dsp, mdl, bytes, period, 48000, 2, 24, TRUE);
    ULONG maxAbs = 0, lpib = 0, lpib2 = 0;
    if (NT_SUCCESS(st)) {
        lpib = Dsp->HdaCapStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaCapStreamBase + HDA_SD_LPIB) : 0;
        LARGE_INTEGER d; d.QuadPart = -(LONGLONG)DurationMs * 10000;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        lpib2 = Dsp->HdaCapStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaCapStreamBase + HDA_SD_LPIB) : 0;
        // Scan BOTH the host buffer (va; where 2ch headset-mic capture lands) and the DSP
        // down-convert buffer (CapPrivVa, used for 4ch DMIC) for the loudest sample.
        { volatile LONG* s = (volatile LONG*)va; ULONG n = bytes / 4;
          for (ULONG i = 0; i < n; i++) { LONG v = s[i]; if (v < 0) { v = -v; } if ((ULONG)v > maxAbs) { maxAbs = (ULONG)v; } } }
        if (Dsp->CapPrivVa && Dsp->CapPrivBytes >= 4) {
            volatile LONG* s = (volatile LONG*)Dsp->CapPrivVa;
            ULONG n = Dsp->CapPrivBytes / 4;
            for (ULONG i = 0; i < n; i++) { LONG v = s[i]; if (v < 0) { v = -v; } if ((ULONG)v > maxAbs) { maxAbs = (ULONG)v; } }
        }
    }
    ULONG pb = Dsp->CapPrivBytes;
    CsSstDspCaptureStop(Dsp);
    IoFreeMdl(mdl);
    MmFreeContiguousMemorySpecifyCache(va, bytes, MmNonCached);
    { ULONG hm[5] = { (ULONG)st, lpib, lpib2, maxAbs, pb };
      CsSstPublishMemDump(L"HsMicRms", hm, 5); }   // status, lpib@start, lpib@end, maxAbsSample, privBytes
    return st;
}

// Full-duplex DAC->ADC LOOPBACK test: play a tone on SSP0.OUT (headset DAC) AND capture SSP0.IN
// (headset ADC) at the same time. With the stub codec in DAC->ADC digital loopback (0x0026=0x4040,
// LoopbackToo=1) + ADCDAT driving (MicOnToo=1), the codec routes the DSP's playback tone back
// through I2S RX->DAC->ADC->I2S TX to the capture. maxAbs != 0 => the SSP0<->codec I2S DATA link
// is alive in BOTH directions and the codec RECEIVES the signal (the software equivalent of the
// TGL "clicks" that proved reception); pure zeros => the I2S data link is physically dead.
// Publishes HsLoop = {playSt, capSt, capLpibStart, capLpibEnd, maxAbs}.
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstDspHeadsetLoopback(_In_ PCSSST_DSP Dsp, _In_ ULONG DurationMs)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->PlaybackReady) { return STATUS_DEVICE_NOT_READY; }
    // SYNTHETIC AUDIO VERIFIER (gated): CmlLoopDmic=1 captures the integrated DMIC array (comp 12)
    // instead of the SSP0 headset mic, and publishes the raw capture as REG_BINARY so a host-side
    // FFT can look for the headset tone LEAKING acoustically into the mics (the only unattended way
    // to check headset output - a positive proves audio). CmlLoopNoTone=1 = ambient baseline (no
    // tone played) to compare the 797 Hz bin against.
    const BOOLEAN loopDmic = (CsSstDiagReadDword(L"CmlLoopDmic", 0) != 0);
    const BOOLEAN noTone   = (CsSstDiagReadDword(L"CmlLoopNoTone", 0) != 0);
    // CmlLoopNoCapture: PLAY ONLY (skip the concurrent SSP0.IN capture). Tests whether the
    // shared-SSP0 capture claims the DAI config and leaves the playback TX direction unset
    // (fw trace shows only dai_capture_params() for SSP0, never dai_playback_params()).
    const BOOLEAN noCap    = (CsSstDiagReadDword(L"CmlLoopNoCapture", 0) != 0);
    PHYSICAL_ADDRESS lo; lo.QuadPart = 0;
    PHYSICAL_ADDRESS hi; hi.QuadPart = 0xFFFFFFFF;
    PHYSICAL_ADDRESS bnd; bnd.QuadPart = 0;

    // --- 1) set up + START the playback tone (SSP0.OUT), leave it running ---
    const ULONG pbBytes = 8192, pbPeriod = 4096;
    PVOID pbVa = MmAllocateContiguousMemorySpecifyCache(pbBytes, lo, hi, bnd, MmNonCached);
    if (!pbVa) { return STATUS_INSUFFICIENT_RESOURCES; }
    {
        PULONG s = (PULONG)pbVa; const LONG AMP = 0x00300000;
        ULONG cycles = CsSstDiagReadDword(L"CmlToneCycles", 17);
        if (cycles == 0 || cycles > 512) { cycles = 17; }
        for (ULONG f = 0; f < 1024; f++) {
            ULONG phase = (f * cycles) % 1024;
            LONG val = (phase < 512) ? AMP : -AMP;
            s[f*2+0] = (ULONG)val; s[f*2+1] = (ULONG)val;
        }
    }
    PMDL pbMdl = IoAllocateMdl(pbVa, pbBytes, FALSE, FALSE, NULL);
    if (!pbMdl) { MmFreeContiguousMemorySpecifyCache(pbVa, pbBytes, MmNonCached); return STATUS_INSUFFICIENT_RESOURCES; }
    {
        PHYSICAL_ADDRESS basePa = MmGetPhysicalAddress(pbVa);
        PFN_NUMBER basePfn = (PFN_NUMBER)((ULONGLONG)basePa.QuadPart >> PAGE_SHIFT);
        PPFN_NUMBER pfns = MmGetMdlPfnArray(pbMdl);
        for (ULONG i = 0; i < pbBytes / PAGE_SIZE; i++) { pfns[i] = basePfn + i; }
        pbMdl->MdlFlags |= MDL_PAGES_LOCKED;
    }
    Dsp->HdaHsVa = pbVa; Dsp->HdaHsMdl = pbMdl; Dsp->HdaHsBytes = pbBytes;
    LONG pe = 0, de = 0, te = 0;
    LONG hsVe = -999; NTSTATUS hsVolSt = STATUS_UNSUCCESSFUL;   // headset PGA volume-set result (muted PGA => silence)
    NTSTATUS pst = CsSstHdaHeadsetPrepare(Dsp, pbMdl, pbBytes, pbPeriod, (USHORT)(0x40 | ((2-1)&0xF)));
    if (NT_SUCCESS(pst)) {
        pst = CsSstSofPcmParams(Dsp, CSSST_HEADSET_HOST_COMPID, Dsp->HdaHsStreamTag,
                                Dsp->HdaHsPageTablePa.LowPart, Dsp->HdaHsPageCount, pbBytes, pbPeriod,
                                48000, 2, 1, 3, 4, 0, &pe);
    }
    if (NT_SUCCESS(pst) && pe == 0 && !noTone) {
        // Same lockstep handshake + CmlTrigFirst ordering as CsSstDspHeadsetTone (the loopback is the
        // path that actually PLAYS for the by-ear test, since the one-shot tone regressed to pe=ED).
        // CmlTrigFirst=1 = Linux order: start the DAI (BCLK flows) THEN power up the codec in lockstep.
        const BOOLEAN lockstep  = (CsSstDiagReadDword(L"CmlLockstep", 1) != 0);
        const BOOLEAN trigFirst = (CsSstDiagReadDword(L"CmlTrigFirst", 0) != 0);
        (VOID)CsSstSofDaiSsp0MclkOn(Dsp, &de);
        if (lockstep && trigFirst) {
            CsSstHdaHeadsetRun(Dsp, TRUE);
            (VOID)CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_TRIG_START, &te);
            CsSstWriteCtlKey(L"LockDone", 0);
            ULONG go = CsSstReadCtlKey(L"LockGo", 0) + 1; if (go == 0) { go = 1; }
            CsSstWriteCtlKey(L"LockGo", go);          // codec power-up while BCLK flows
            for (ULONG i = 0; i < 300; i++) {
                LARGE_INTEGER d; d.QuadPart = -5LL * 1000 * 10;
                KeDelayExecutionThread(KernelMode, FALSE, &d);
                if (CsSstReadCtlKey(L"LockDone", 0) != 0) { break; }
            }
        } else {
            if (lockstep) {
                CsSstWriteCtlKey(L"LockDone", 0);
                ULONG go = CsSstReadCtlKey(L"LockGo", 0) + 1; if (go == 0) { go = 1; }
                CsSstWriteCtlKey(L"LockGo", go);
                for (ULONG i = 0; i < 300; i++) {
                    LARGE_INTEGER d; d.QuadPart = -5LL * 1000 * 10;
                    KeDelayExecutionThread(KernelMode, FALSE, &d);
                    if (CsSstReadCtlKey(L"LockDone", 0) != 0) { break; }
                }
                LARGE_INTEGER s; s.QuadPart = -30LL * 1000 * 10; KeDelayExecutionThread(KernelMode, FALSE, &s);
            }
            CsSstHdaHeadsetRun(Dsp, TRUE);
            (VOID)CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_TRIG_START, &te);
        }
        ULONG g = CsSstDiagReadDword(L"CmlToneGain", 0x10000); ULONG gains[2] = { g, g };
        hsVolSt = CsSstSofCompSetVolume(Dsp, CSSST_HEADSET_VOL_COMPID, 2, gains, &hsVe);
    }

    // --- 2) start CAPTURE (SSP0.IN) concurrently, wait, scan ---
    const ULONG capBytes = 12288, capPeriod = 6144;
    PVOID capVa = MmAllocateContiguousMemorySpecifyCache(capBytes, lo, hi, bnd, MmNonCached);
    PMDL capMdl = NULL; ULONG maxAbs = 0, lpib = 0, lpib2 = 0; NTSTATUS cst = STATUS_INSUFFICIENT_RESOURCES;
    ULONG pbLpib1 = 0, pbLpib2 = 0;   // PLAYBACK (SSP0.OUT) host-DMA position: does data flow host->DSP?
    if (capVa) {
        RtlZeroMemory(capVa, capBytes);
        capMdl = IoAllocateMdl(capVa, capBytes, FALSE, FALSE, NULL);
        if (capMdl) {
            PHYSICAL_ADDRESS basePa = MmGetPhysicalAddress(capVa);
            PFN_NUMBER basePfn = (PFN_NUMBER)((ULONGLONG)basePa.QuadPart >> PAGE_SHIFT);
            PPFN_NUMBER pfns = MmGetMdlPfnArray(capMdl);
            for (ULONG i = 0; i < capBytes / PAGE_SIZE; i++) { pfns[i] = basePfn + i; }
            capMdl->MdlFlags |= MDL_PAGES_LOCKED;
            if (!noCap) {
                cst = CsSstDspCaptureStart(Dsp, capMdl, capBytes, capPeriod, 48000, 2, 24, (BOOLEAN)!loopDmic);
            }
        }
    }
    if (noCap) {
        // PLAY-ONLY: no capture on SSP0; just let the tone play out SSP0.OUT and sample the
        // playback host-DMA position, so the codec/DAC gets an uncontested TX-only stream.
        pbLpib1 = Dsp->HdaHsStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB) : 0;
        LARGE_INTEGER d; d.QuadPart = -(LONGLONG)DurationMs * 10000;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        pbLpib2 = Dsp->HdaHsStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB) : 0;
    }
    if (NT_SUCCESS(cst)) {
        lpib = Dsp->HdaCapStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaCapStreamBase + HDA_SD_LPIB) : 0;
        pbLpib1 = Dsp->HdaHsStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB) : 0;
        LARGE_INTEGER d; d.QuadPart = -(LONGLONG)DurationMs * 10000;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        lpib2 = Dsp->HdaCapStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaCapStreamBase + HDA_SD_LPIB) : 0;
        pbLpib2 = Dsp->HdaHsStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaHsStreamBase + HDA_SD_LPIB) : 0;
        { volatile LONG* s = (volatile LONG*)capVa; ULONG n = capBytes / 4;
          for (ULONG i = 0; i < n; i++) { LONG v = s[i]; if (v < 0) { v = -v; } if ((ULONG)v > maxAbs) { maxAbs = (ULONG)v; } } }
        if (Dsp->CapPrivVa && Dsp->CapPrivBytes >= 4) {
            volatile LONG* s = (volatile LONG*)Dsp->CapPrivVa; ULONG n = Dsp->CapPrivBytes / 4;
            for (ULONG i = 0; i < n; i++) { LONG v = s[i]; if (v < 0) { v = -v; } if ((ULONG)v > maxAbs) { maxAbs = (ULONG)v; } }
        }
        // Publish the raw DMIC capture for host-side FFT (headset-tone-leakage detector). Prefer the
        // private 4ch DMA buffer (raw DMIC); fall back to the reduced buffer. REG_BINARY, capped 32KB.
        if (loopDmic) {
            if (Dsp->CapPrivVa && Dsp->CapPrivBytes) {
                ULONG n = Dsp->CapPrivBytes; if (n > 32768) { n = 32768; }
                CsSstPublishBinary(L"DmicCapPriv", Dsp->CapPrivVa, n);
                ULONG info[4] = { Dsp->CapPrivBytes, capBytes, maxAbs, (ULONG)noTone };
                CsSstPublishMemDump(L"DmicCapInfo", info, 4);
            }
            if (capVa) {
                ULONG n = capBytes; if (n > 32768) { n = 32768; }
                CsSstPublishBinary(L"DmicCap", capVa, n);
            }
        }
    }

    // Firmware DMA-trace snapshot (gated TraceEnable), taken WHILE the SSP0.OUT stream is
    // still running, so the ring holds what ssp.c/dai.c/the copier actually did for this
    // playback (fmt/mclk program, trigger, copier source/produced bytes). The one-shot tone
    // path (CsSstDspHeadsetTone) regressed to pe=0xFFFFFFED, so this loopback is the vehicle.
    // Decode the published "SofTrace" REG_BINARY with the SOF sof-cnl.ldc dictionary.
    if (CsSstDiagReadDword(L"TraceEnable", 0) != 0) {
        (VOID)CsSstSofServiceNotify(Dsp);
        LARGE_INTEGER td; td.QuadPart = -5000000;   // 500 ms: let the fw ring flush SSP0 logs
        KeDelayExecutionThread(KernelMode, FALSE, &td);
        CsSstSofTracePublish(Dsp);
    }

    // --- 3) stop capture + playback, free everything ---
    CsSstDspCaptureStop(Dsp);
    (VOID)CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_TRIG_STOP, &te);
    CsSstHdaHeadsetRun(Dsp, FALSE);
    { LONG fe = 0; (VOID)CsSstSofTrigger(Dsp, CSSST_HEADSET_HOST_COMPID, CSSST_SOF_PCM_FREE, &fe); }   // release tag-2 host channel
    CsSstPublishMclkLive(0);
    if (Dsp->HdaHsMdl) { IoFreeMdl(Dsp->HdaHsMdl); Dsp->HdaHsMdl = NULL; }
    if (Dsp->HdaHsVa) { MmFreeContiguousMemorySpecifyCache(Dsp->HdaHsVa, pbBytes, MmNonCached); Dsp->HdaHsVa = NULL; }
    if (Dsp->HdaHsBdl) { MmFreeContiguousMemory(Dsp->HdaHsBdl); Dsp->HdaHsBdl = NULL; }
    if (Dsp->HdaHsPageTable) { MmFreeContiguousMemory(Dsp->HdaHsPageTable); Dsp->HdaHsPageTable = NULL; }
    if (capMdl) { IoFreeMdl(capMdl); }
    if (capVa) { MmFreeContiguousMemorySpecifyCache(capVa, capBytes, MmNonCached); }
    { ULONG hl[5] = { (ULONG)pst, (ULONG)cst, lpib, lpib2, maxAbs };
      CsSstPublishMemDump(L"HsLoop", hl, 5); }   // playSt, capSt, capLpibStart, capLpibEnd, maxAbs
    { ULONG pl[6] = { pbLpib1, pbLpib2, (pbLpib2 != pbLpib1) ? 1u : 0u, (ULONG)pe,
                      (ULONG)hsVe, (ULONG)hsVolSt };
      CsSstPublishMemDump(L"HsPbLpib", pl, 6); }  // pb lpib@start/end, advancing?, pcmErr, VOLUME replyErr, VOLUME ntStatus
    return NT_SUCCESS(cst) ? STATUS_SUCCESS : cst;
}

VOID
CsSstDspDestroy(_In_opt_ PCSSST_DSP Dsp)
{
    if (!Dsp) {
        return;
    }
    if (Dsp->StreamActive) {
        CsSstDspStreamStop(Dsp);
    }
    if (Dsp->CaptureActive) {
        CsSstDspCaptureStop(Dsp);             // frees the 4ch capture DMA buffer
    }
    // Stop any running audio stream and free its DMA buffers, free the fw-trace buffers,
    // release the DSP IPC interrupt, free the CL-DMA staging (cAVS 1.5), and power the DSP
    // core down so the device can be cleanly disabled/removed and re-started without leaks.
    CsSstSofTraceCleanup(Dsp);                // frees the fw-trace DMA buffers (no-op if off)
    CsSstHdaCodeLoaderCleanup(Dsp);           // stops the HDA stream + frees Hda* buffers
    CsSstIpcDisconnectInterrupt(Dsp);
    CsSstCldmaCleanup(Dsp);                   // safe if already cleaned (null-checked)
    if (Dsp->Platform && Dsp->Platform->Ops && Dsp->Platform->Ops->PowerDown && Dsp->BarBase) {
        (VOID)Dsp->Platform->Ops->PowerDown(Dsp);
    }
    ExFreePool(Dsp);
}
