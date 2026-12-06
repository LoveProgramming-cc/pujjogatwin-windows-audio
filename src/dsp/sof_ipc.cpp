#include "puj_dai.h"
/*++
    dsp/sof_ipc.cpp - SOF IPC transport for cAVS 1.8 (Comet Lake / CNL).

    First milestone: receive the SOF firmware's unsolicited boot notification
    (FW_READY) over the DSP->host IPC. After the base firmware enters (FW status
    reaches FW_ENTERED), the firmware posts a message by writing HIPCTDR with the
    BUSY bit (extension in HIPCTDD). The host reads it, acknowledges by clearing
    HIPCTDR BUSY (write-1-to-clear) and setting HIPCTDA DONE. Catching this proves
    two-way host<->firmware communication.

    DSP->host IPC handshake modeled on the Linux SOF driver's CNL path
    (sound/soc/sof/intel/cnl.c) as a specification; no GPL code is copied.
--*/
#include "sof_ipc.h"
#include "cavs18_regs.h"
#include "hda_regs.h"

extern "C" VOID CsSstPublishBinary(_In_ PCWSTR Name, _In_reads_bytes_(Len) const VOID* Data, _In_ ULONG Len);
extern "C" VOID CsSstPublishMemDump(_In_ PCWSTR Prefix, _In_reads_(Count) const ULONG* Data, _In_ ULONG Count);
extern "C" ULONG CsSstDiagReadDword(_In_ PCWSTR Name, _In_ ULONG Default);
extern "C" VOID CsSstPublishMclkLive(_In_ ULONG State);

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofIpcWaitFwReady(_In_ PCSSST_DSP Dsp, _In_ ULONG TimeoutMs)
{
    PAGED_CODE();

    Dsp->FwReadyReceived = FALSE;
    Dsp->DiagIpcPrimary  = 0;
    Dsp->DiagIpcExt      = 0;

    for (ULONG ms = 0; ; ms++) {
        ULONG tdr = CsSstDspRead32(Dsp, CAVS18_REG_HIPCTDR);
        if (tdr & CAVS18_HIPCTDR_BUSY) {
            // A DSP->host message is pending: snapshot header + extension.
            Dsp->DiagIpcPrimary = tdr;
            Dsp->DiagIpcExt     = CsSstDspRead32(Dsp, CAVS18_REG_HIPCTDD);
            Dsp->FwReadyReceived = TRUE;

            // Acknowledge: clear HIPCTDR BUSY (write-1-to-clear), signal DONE.
            CsSstDspUpdateBits(Dsp, CAVS18_REG_HIPCTDR,
                               CAVS18_HIPCTDR_BUSY, CAVS18_HIPCTDR_BUSY);
            CsSstDspUpdateBits(Dsp, CAVS18_REG_HIPCTDA,
                               CAVS18_HIPCTDA_DONE, CAVS18_HIPCTDA_DONE);

            if ((tdr & CAVS_SOF_IPC_PANIC_MAGIC_MASK) == CAVS_SOF_IPC_PANIC_MAGIC) {
                DBGPRINT("sof-ipc: firmware PANIC posted (HIPCTDR=0x%08x, ext=0x%08x)",
                         tdr, Dsp->DiagIpcExt);
                return STATUS_UNSUCCESSFUL;
            }
            DBGPRINT("sof-ipc: FW notification HIPCTDR=0x%08x ext=0x%08x", tdr, Dsp->DiagIpcExt);
            return STATUS_SUCCESS;
        }
        if (ms >= TimeoutMs) {
            return STATUS_IO_TIMEOUT;
        }
        LARGE_INTEGER d; d.QuadPart = -10000;   // 1 ms
        KeDelayExecutionThread(KernelMode, FALSE, &d);
    }
}

_IRQL_requires_max_(DISPATCH_LEVEL)
ULONG
CsSstSofServiceNotify(_In_ PCSSST_DSP Dsp)
{
    // Runtime DSP->host notification pump. The firmware posts a message on
    // HIPCTDR|BUSY and spins until the host clears BUSY and raises HIPCTDA DONE.
    // Without this the channel stays BUSY after the first notification and the
    // firmware's pipeline/position updates stall. We don't need the payload here
    // (position lives in the stream window) - just drain + acknowledge. Bounded
    // loop in case several are queued.
    // Stream timers may run simultaneously on separate processors.
    if (InterlockedCompareExchange(&Dsp->NotifyInProgress, 1, 0) != 0) { return 0; }
    ULONG serviced = 0;
    for (ULONG i = 0; i < 8; i++) {
        ULONG tdr = CsSstDspRead32(Dsp, CAVS18_REG_HIPCTDR);
        if (!(tdr & CAVS18_HIPCTDR_BUSY)) { break; }

        Dsp->DiagIpcPrimary = tdr;
        Dsp->DiagIpcExt     = CsSstDspRead32(Dsp, CAVS18_REG_HIPCTDD);
        if ((tdr & CAVS_SOF_IPC_PANIC_MAGIC_MASK) == CAVS_SOF_IPC_PANIC_MAGIC) {
            Dsp->DiagFwPanic = tdr;
        }
        // Acknowledge: clear HIPCTDR BUSY (write-1-to-clear), raise HIPCTDA DONE.
        CsSstDspUpdateBits(Dsp, CAVS18_REG_HIPCTDR,
                           CAVS18_HIPCTDR_BUSY, CAVS18_HIPCTDR_BUSY);
        CsSstDspUpdateBits(Dsp, CAVS18_REG_HIPCTDA,
                           CAVS18_HIPCTDA_DONE, CAVS18_HIPCTDA_DONE);
        serviced++;
    }
    Dsp->DiagNotifyCount += serviced;
    InterlockedExchange(&Dsp->NotifyInProgress, 0);
    return serviced;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS
SendLocked(_In_ PCSSST_DSP Dsp,
                _In_reads_bytes_(MsgSize) const VOID* Msg, _In_ ULONG MsgSize,
                _Out_opt_ ULONG* ReplyCmd, _Out_opt_ LONG* ReplyError, _In_ ULONG TimeoutMs,
                _Out_opt_ ULONG* PcmPositionOffset)
{
    PAGED_CODE();

    if (ReplyCmd)   { *ReplyCmd = 0; }
    if (ReplyError) { *ReplyError = 0; }
    if (Dsp->SofHostBoxOffset == 0 || MsgSize == 0 || MsgSize > Dsp->SofHostBoxSize) {
        return STATUS_INVALID_PARAMETER;
    }

    // The initiator channel must be idle before we post a new request.
    for (ULONG us = 0; (CsSstDspRead32(Dsp, CAVS18_REG_HIPCIDR) & CAVS18_HIPCIDR_BUSY); us += 10) {
        if (us >= 50000) { return STATUS_DEVICE_BUSY; }
        KeStallExecutionProcessor(10);
    }

    // Write the message into the host->DSP (DOWNBOX) mailbox, dword by dword.
    const ULONG* src = (const ULONG*)Msg;
    ULONG dwords = (MsgSize + 3) / 4;
    for (ULONG i = 0; i < dwords; i++) {
        CsSstDspWrite32(Dsp, Dsp->SofHostBoxOffset + i * 4, src[i]);
    }
    KeMemoryBarrier();

    // Ring the doorbell (mailbox path: BUSY only, command is in the mailbox).
    CsSstDspWrite32(Dsp, CAVS18_REG_HIPCIDR, CAVS18_HIPCIDR_BUSY);

    // Wait for the DSP to complete the request (HIPCIDA DONE).
    NTSTATUS status = STATUS_IO_TIMEOUT;
    for (ULONG ms = 0; ms <= TimeoutMs; ms++) {
        if (CsSstDspRead32(Dsp, CAVS18_REG_HIPCIDA) & CAVS18_HIPCIDA_DONE) {
            status = STATUS_SUCCESS;
            break;
        }
        LARGE_INTEGER d; d.QuadPart = -10000;   // 1 ms
        KeDelayExecutionThread(KernelMode, FALSE, &d);
    }

    if (NT_SUCCESS(status)) {
        // Reply is written back into the same (DOWNBOX) mailbox: {size, cmd, error}.
        ULONG rsize = CsSstDspRead32(Dsp, Dsp->SofHostBoxOffset + 0);
        ULONG rcmd  = CsSstDspRead32(Dsp, Dsp->SofHostBoxOffset + 4);
        LONG  rerr  = (LONG)CsSstDspRead32(Dsp, Dsp->SofHostBoxOffset + 8);
        if (ReplyCmd)   { *ReplyCmd = rcmd; }
        if (ReplyError) { *ReplyError = rerr; }
        if (PcmPositionOffset && rerr == 0) {
            if (rsize < 20) { status = STATUS_DEVICE_PROTOCOL_ERROR; }
            else { *PcmPositionOffset = CsSstDspRead32(Dsp, Dsp->SofHostBoxOffset + 16); }
        }
        DBGPRINT("sof-ipc: reply size=%u cmd=0x%08x error=%d", rsize, rcmd, rerr);
    } else {
        DBGPRINT("sof-ipc: send timeout (HIPCIDA no DONE), HIPCIDR=0x%08x HIPCIDA=0x%08x",
                 CsSstDspRead32(Dsp, CAVS18_REG_HIPCIDR), CsSstDspRead32(Dsp, CAVS18_REG_HIPCIDA));
    }

    // Acknowledge completion: clear HIPCIDA DONE (write-1-to-clear).
    CsSstDspUpdateBits(Dsp, CAVS18_REG_HIPCIDA, CAVS18_HIPCIDA_DONE, CAVS18_HIPCIDA_DONE);
    return status;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofIpcSend(_In_ PCSSST_DSP Dsp, _In_reads_bytes_(MsgSize) const VOID* Msg, _In_ ULONG MsgSize,
                _Out_opt_ ULONG* ReplyCmd, _Out_opt_ LONG* ReplyError, _In_ ULONG TimeoutMs,
                _Out_opt_ ULONG* PcmPositionOffset)
{
    // A KMUTEX permits the firmware loader to send replay messages on this thread.
    KeWaitForSingleObject(&Dsp->FirmwareLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = SendLocked(Dsp, Msg, MsgSize, ReplyCmd, ReplyError, TimeoutMs, PcmPositionOffset);
    KeReleaseMutex(&Dsp->FirmwareLock, FALSE);
    return status;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofPcmParams(_In_ PCSSST_DSP Dsp, _In_ ULONG CompId, _In_ ULONG StreamTag,
                  _In_ ULONG BufPhysLow, _In_ ULONG Pages, _In_ ULONG Size,
                  _In_ ULONG HostPeriodBytes, _In_ ULONG Rate, _In_ ULONG Channels,
                  _In_ ULONG FrameFmt, _In_ ULONG ValidBytes, _In_ ULONG ContainerBytes,
                  _In_ ULONG Direction, _Out_opt_ LONG* ReplyError)
{
    PAGED_CODE();

    // sof_ipc_pcm_params (108): hdr{size,cmd}, comp_id, flags, reserved[2],
    //   params(sof_ipc_stream_params, 84 bytes starting at offset 24).
    UCHAR msg[108];
    RtlZeroMemory(msg, sizeof(msg));
    ULONG* w = (ULONG*)msg;
    w[0] = sizeof(msg);                 // hdr.size
    w[1] = 0x60010000;                  // GLB_STREAM | PCM_PARAMS
    w[2] = CompId;                      // comp_id
    // w[3] flags = 0 ; w[4..5] reserved

    UCHAR* p = msg + 24;                // stream_params
    ULONG* pw = (ULONG*)p;
    pw[0] = 84;                         // stream_params.hdr.size
    pw[1] = 28;                         // buffer.hdr.size
    pw[2] = BufPhysLow;                 // buffer.phy_addr
    pw[3] = Pages;                      // buffer.pages
    pw[4] = Size;                       // buffer.size
    // pw[5..7] buffer.reserved[3]
    pw[8]  = Direction;                 // 0 = PLAYBACK, 1 = CAPTURE
    pw[9]  = FrameFmt;                  // frame_fmt (SOF_IPC_FRAME_*)
    pw[10] = 0;                         // buffer_fmt = interleaved
    pw[11] = Rate;                      // rate
    USHORT* h = (USHORT*)(p + 48);
    h[0] = (USHORT)StreamTag;           // stream_tag
    h[1] = (USHORT)Channels;            // channels
    h[2] = (USHORT)ValidBytes;          // sample_valid_bytes
    h[3] = (USHORT)ContainerBytes;      // sample_container_bytes
    *(ULONG*)(p + 56) = HostPeriodBytes;
    USHORT* cm = (USHORT*)(p + 68);     // chmap[8]: identity for the active channels
    for (ULONG i = 0; i < 8; i++) { cm[i] = (i < Channels) ? (USHORT)i : 0xFFFF; }

    DBGPRINT("sof-pcm: PCM_PARAMS comp=%lu tag=%lu rate=%lu ch=%lu dir=%lu buf=0x%x/%lupg period=%lu",
             CompId, StreamTag, Rate, Channels, Direction, BufPhysLow, Pages, HostPeriodBytes);
    return CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, ReplyError, 400, &Dsp->SofPosnOffset);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofDaiConfigSsp0(_In_ PCSSST_DSP Dsp, _In_ ULONG Flags, _Out_opt_ LONG* ReplyError)
{
    PAGED_CODE();
    // sof_ipc_dai_config (112) for SSP1 -> MAX98357A speaker, matching the board
    // topology (the speaker is on SSP1; SSP0 is the RT5682 headset): I2S|CONT|CBC_CFC
    // (0x4011), mclk 24M, bclk 2.304M, fsync 48k, 2 slots x 24-bit, 24 valid bits,
    // SSP as clock provider. Flags carries the stage (HW_PARAMS etc).
    UCHAR msg[112];
    RtlZeroMemory(msg, sizeof(msg));
    ULONG* w = (ULONG*)msg;
    w[0] = sizeof(msg);                 // hdr.size
    w[1] = 0x80010000;                  // GLB_DAI | DAI_CONFIG
    w[2] = 1;                           // type = SOF_DAI_INTEL_SSP
    w[3] = 1;                           // dai_index = 1 (SSP1, speaker)
    *(USHORT*)(msg + 16) = 0x4011;      // format (I2S | CONT | CBC_CFC)
    msg[18] = 0;                        // group_id
    msg[19] = (UCHAR)(Flags & 0xFF);    // flags (stage)
    // reserved[8] @ msg+20..51 (zero)
    // ssp params @ msg+52 (sof_ipc_dai_ssp_params, 60 bytes)
    UCHAR* s = msg + 52;
    *(ULONG*)(s + 0)  = 60;             // hdr.size
    *(USHORT*)(s + 4) = 0;              // reserved1
    *(USHORT*)(s + 6) = 0;              // mclk_id
    *(ULONG*)(s + 8)  = 24000000;       // mclk_rate
    *(ULONG*)(s + 12) = 48000;          // fsync_rate
    *(ULONG*)(s + 16) = 2304000;        // bclk_rate (SSP1)
    *(ULONG*)(s + 20) = 2;              // tdm_slots
    *(ULONG*)(s + 24) = 0;              // rx_slots
    *(ULONG*)(s + 28) = 3;              // tx_slots
    *(ULONG*)(s + 32) = 24;             // sample_valid_bits
    *(USHORT*)(s + 36) = 24;            // tdm_slot_width (SSP1 = 24)
    *(ULONG*)(s + 40) = 1;              // mclk_direction
    // frame_pulse_width/tdm_padding/clks_control/quirks/bclk_delay = 0
    DBGPRINT("sof-dai: SSP0 DAI_CONFIG flags=0x%x", Flags);
    return CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, ReplyError, 300);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofDaiConfigSsp1Tgl(_In_ PCSSST_DSP Dsp, _In_ ULONG Flags, _Out_opt_ LONG* ReplyError)
{
    PAGED_CODE();
    // sof_ipc_dai_config (112) for the Tiger Lake speaker DAI: SSP1 -> 2x MAX98373
    // TDM. Must byte-match the SSP1 config in sof-tgl-pipe.bin (the topology-load
    // stage) except for the stage Flags - this re-sends it with HW_PARAMS to START
    // the SSP1 clocks at stream time. DSP_B | CONT | CBC_CFC (0x4015), mclk 24.576M,
    // bclk 12.288M, fsync 48k, 8 TDM slots x 32-bit, 32 valid bits, tx slots 0-3.
    UCHAR msg[112];
    RtlZeroMemory(msg, sizeof(msg));
    ULONG* w = (ULONG*)msg;
    w[0] = sizeof(msg);                 // hdr.size
    w[1] = 0x80010000;                  // GLB_DAI | DAI_CONFIG
    w[2] = 1;                           // type = SOF_DAI_INTEL_SSP
    w[3] = 1;                           // dai_index = 1 (SSP1, speaker)
    *(USHORT*)(msg + 16) = 0x4015;      // format (DSP_B | CONT | CBC_CFC)
    msg[18] = 0;                        // group_id
    msg[19] = (UCHAR)(Flags & 0xFF);    // flags (stage)
    UCHAR* s = msg + 52;
    *(ULONG*)(s + 0)  = 60;             // hdr.size
    *(USHORT*)(s + 4) = 0;              // reserved1
    *(USHORT*)(s + 6) = 0;              // mclk_id
    *(ULONG*)(s + 8)  = 24576000;       // mclk_rate
    *(ULONG*)(s + 12) = 48000;          // fsync_rate
    *(ULONG*)(s + 16) = 12288000;       // bclk_rate (SSP1, MAX98373 TDM)
    *(ULONG*)(s + 20) = 8;              // tdm_slots
    *(ULONG*)(s + 24) = 0;              // rx_slots
    *(ULONG*)(s + 28) = 3;              // tx_slots (0-1: 2ch on the first two of 8 slots)
    *(ULONG*)(s + 32) = 32;             // sample_valid_bits
    *(USHORT*)(s + 36) = 32;            // tdm_slot_width (SSP1 = 32)
    *(ULONG*)(s + 40) = 1;              // mclk_direction
    // clks_control (registry Ssp1ClksControl, default 0xC0 = MCLK_ES|BCLK_ES): the SSP1 clocks
    // start at HW_PARAMS and keep running across TRIG_STOP until HW_FREE, which the stop path
    // skips (Ssp1KeepClocks) - so the always-enabled MAX98373 amps never see the clocks stop
    // and restart, which clicked at the start of every speaker sound (Volta, 2026-10-28).
    *(ULONG*)(s + 48) = CsSstDiagReadDword(L"Ssp1ClksControl", 0xC0);
    DBGPRINT("sof-dai: TGL SSP1 DAI_CONFIG flags=0x%x", Flags);
    return CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, ReplyError, 300);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofDaiConfigHda(_In_ PCSSST_DSP Dsp, _In_ ULONG DaiIndex, _In_ ULONG Flags,
                     _In_ ULONG LinkDmaCh, _Out_opt_ LONG* ReplyError)
{
    PAGED_CODE();
    // sof_ipc_dai_config (216, the union size the kernel sends) for an HDA link DAI (HDMI/DP):
    // base 52 bytes + sof_ipc_dai_hda_params {hdr.size, link_dma_ch, rate, channels}. Matches
    // the topology-load config in the replay blob except for the stage Flags and the real link
    // DMA channel (stream tag - 1) - what Linux sends at hw_params (flags 0x11 = HW_PARAMS |
    // 2-step-stop quirk) and at stop (HW_FREE, channel invalid).
    UCHAR msg[216];
    RtlZeroMemory(msg, sizeof(msg));
    ULONG* w = (ULONG*)msg;
    w[0] = sizeof(msg);                 // hdr.size
    w[1] = 0x80010000;                  // GLB_DAI | DAI_CONFIG
    w[2] = 3;                           // type = SOF_DAI_INTEL_HDA
    w[3] = DaiIndex;
    msg[19] = (UCHAR)(Flags & 0xFF);    // flags (stage + quirks)
    *(ULONG*)(msg + 56) = LinkDmaCh;    // hda.link_dma_ch
    *(ULONG*)(msg + 60) = 48000;        // hda.rate
    *(ULONG*)(msg + 64) = 2;            // hda.channels
    DBGPRINT("sof-dai: HDA%lu DAI_CONFIG flags=0x%x link_dma_ch=%ld", DaiIndex, Flags, (LONG)LinkDmaCh);
    return CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, ReplyError, 300);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofDmicDaiConfig(_In_ PCSSST_DSP Dsp, _In_ ULONG Flags, _Out_opt_ LONG* ReplyError)
{
    PAGED_CODE();
    // sof_ipc_dai_config (216) for DMIC0 (integrated mics), byte-identical to the
    // topology-load config in sof-cml-pipe.bin (which the firmware already accepted)
    // except for the stage Flags. 48 kHz, s32 (fifo_bits 32), 2 active PDM controllers
    // (mics A+B each) = 4 channels. Layout per sof_ipc_dai_dmic_params + pdm[4].
    UCHAR msg[216];
    RtlZeroMemory(msg, sizeof(msg));
    ULONG* w = (ULONG*)msg;
    w[0] = sizeof(msg);                 // hdr.size = 216
    w[1] = 0x80010000;                  // GLB_DAI | DAI_CONFIG
    w[2] = 2;                           // type = SOF_DAI_INTEL_DMIC
    w[3] = 0;                           // dai_index = 0 (DMIC0)
    *(USHORT*)(msg + 16) = 0;           // format = 0 (DMIC ignores I2S fmt bits)
    msg[18] = 0;                        // group_id
    msg[19] = (UCHAR)(Flags & 0xFF);    // flags (stage)
    // reserved[8] @ 20..51 = 0
    UCHAR* d = msg + 52;                // sof_ipc_dai_dmic_params (164)
    *(ULONG*)(d + 0)  = 0;              // dmic.hdr.size (kernel leaves 0)
    *(ULONG*)(d + 4)  = 1;              // driver_ipc_version
    *(ULONG*)(d + 8)  = 2400000;        // pdmclk_min
    *(ULONG*)(d + 12) = 4800000;        // pdmclk_max
    *(ULONG*)(d + 16) = 48000;          // fifo_fs
    *(ULONG*)(d + 20) = 0;              // reserved_1
    *(USHORT*)(d + 24) = 32;            // fifo_bits
    *(USHORT*)(d + 26) = 0;             // fifo_bits_b
    *(USHORT*)(d + 28) = 40;            // duty_min
    *(USHORT*)(d + 30) = 60;            // duty_max
    *(ULONG*)(d + 32) = 2;              // num_pdm_active (2 controllers = 4ch; matches stock tplg)
    *(ULONG*)(d + 36) = 0;              // wake_up_time
    *(ULONG*)(d + 40) = 0;              // min_clock_on_time
    *(ULONG*)(d + 44) = 400;            // unmute_ramp_time
    // reserved[5] @ d+48..67 = 0
    // pdm[4] @ d+68, 24 bytes each: hdr.size(u32), id,mic_a,mic_b,pol_a,pol_b,clk_edge,skew (u16x7), reserved[3]
    // The board's internal mics live across BOTH PDM controllers; the proven-working stock
    // sof-cml-rt5682-max98357a.tplg drives DMIC0 with num_pdm_active=2 (ctrl 0 + ctrl 1,
    // mics A+B each) = 4ch @ 48k. 1 controller (2ch) produced no data - that was the bug,
    // not a firmware wall. Both controllers' CLK/DATA pads must be muxed native (driver).
    {   // pdm[0]: controller 0, mics A+B
        UCHAR* p = d + 68;
        *(ULONG*)(p + 0)  = 0;          // pdm.hdr.size
        *(USHORT*)(p + 4) = 0;          // id = controller 0
        *(USHORT*)(p + 6) = 1;          // enable_mic_a
        *(USHORT*)(p + 8) = 1;          // enable_mic_b
    }
    {   // pdm[1]: controller 1, mics A+B
        UCHAR* p = d + 68 + 24;
        *(ULONG*)(p + 0)  = 0;          // pdm.hdr.size
        *(USHORT*)(p + 4) = 1;          // id = controller 1
        *(USHORT*)(p + 6) = 1;          // enable_mic_a
        *(USHORT*)(p + 8) = 1;          // enable_mic_b
    }
    // pdm[2..3] left zero
    DBGPRINT("sof-dai: DMIC0 DAI_CONFIG flags=0x%x", Flags);
    return CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, ReplyError, 400);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofDaiSsp0MclkOn(_In_ PCSSST_DSP Dsp, _Out_opt_ LONG* ReplyError)
{
    PAGED_CODE();
    if (Dsp->Platform->Platform == CsSstPlatformAdln) {
        UCHAR msg[sizeof(PujHeadsetConfig)];
        RtlCopyMemory(msg, PujHeadsetConfig, sizeof(msg));
        msg[19] = CSSST_SOF_DAI_FLAGS_HW_PARAMS;
        return CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, ReplyError, 300);
    }
    // Enable the SSP0 MCLK output (24 MHz) WITHOUT a stream, so the RT5682 headset
    // codec on SSP0 gets its clock (its PLL locks and the register core wakes). SOF
    // turns MCLK on at DAI_CONFIG time when clks_control has MCLK_AON (BIT8=0x100).
    // SSP0 params per the board topology (SSP0-Codec): I2S, mclk 24M, bclk 2.4M,
    // fsync 48k, 2 slots x 25-bit, 24 valid bits, SSP = provider.
    UCHAR msg[112];
    RtlZeroMemory(msg, sizeof(msg));
    ULONG* w = (ULONG*)msg;
    w[0] = sizeof(msg);
    w[1] = 0x80010000;                  // GLB_DAI | DAI_CONFIG
    w[2] = 1;                           // type = SOF_DAI_INTEL_SSP
    w[3] = 0;                           // dai_index = 0 (SSP0, headset)
    // SSP0 clocking differs by platform: CML RT5682 = mclk 24M / bclk 2.4M / 25-bit;
    // TGL RT5682 = mclk 24.576M / bclk 3.072M / 32-bit (board topology SSP0-Codec).
    BOOLEAN isTgl = (Dsp->Platform && Dsp->Platform->Platform == CsSstPlatformTgl);
    ULONG mclk = isTgl ? 24576000 : 24000000;
    ULONG bclk = isTgl ? 3072000  : 2400000;
    USHORT slotW = isTgl ? 32 : 25;
    ULONG validBits = isTgl ? 32 : 24;   // MUST match the SSP0 config in the replay blob
                                          // (TGL headset: 32 valid in 32 slot = Linux, bpftrace-confirmed)
    // SSP0 (RT5682 headset) format DIFFERS by platform (IPC4 vs IPC3 firmware):
    //  - TGL (IPC4): fmt 0x4001 (I2S | CBC_CFC, NO CONT), valid_bits 32 - EXACTLY what the Linux
    //    kernel sends (bpftrace-verified) and PROVEN AUDIBLE on Volta. Keep 0x4001 for TGL.
    //  - CML (IPC3): fmt 0x4011 (I2S | CONT | CBC_CFC). CORRECTION (2026-10-28): the earlier
    //    "CML uses 0x4001" ftrace reading was the TOPOLOGY value; the SOF *firmware* DMA trace
    //    (decoded) proves CML's fw actually programs SSP0 with 0x4011 (CONT)
    //    at the hw_params stage - same as our WORKING speaker on SSP1 - and ALSO logs "ssp.c:712
    //    enabled MCLK clocks" which requires clks_control & MCLK_ES (BIT6=0x40). Matching BOTH
    //    (Ssp0Fmt=0x4011 + Ssp0ClksControl=0x40) makes our fw trace identical to working Linux.
    //    NOTE: this did NOT by itself restore CML headset audio - see memory cml-headset-output-
    //    alive (the remaining wall is the 2-driver DSP<->codec coordination, not this config).
    //    MCLK_ES is ON by default on CML (Ssp0ClksControl=0x40, below): the early shared-SSP_MCLK
    //    speaker-silence caveat did not reproduce - Kled's speaker+headset validation all ran on 0x40.
    USHORT fmt = isTgl ? 0x4001 : 0x4011;
    if (isTgl) {
        validBits = CsSstDiagReadDword(L"Ssp0ValidBits", 32);
        slotW     = (USHORT)CsSstDiagReadDword(L"Ssp0SlotWidth", 32);
        bclk      = CsSstDiagReadDword(L"Ssp0Bclk", 3072000);
    }
    fmt = (USHORT)CsSstDiagReadDword(L"Ssp0Fmt", fmt);   // registry-tunable, both platforms
    *(USHORT*)(msg + 16) = fmt;         // I2S | CBC_CFC, gated (no CONT)
    msg[19] = CSSST_SOF_DAI_FLAGS_HW_PARAMS;  // HW_PARAMS stage
    UCHAR* s = msg + 52;
    *(ULONG*)(s + 0)  = 60;
    *(USHORT*)(s + 6) = 0;              // mclk_id
    *(ULONG*)(s + 8)  = mclk;           // mclk_rate
    *(ULONG*)(s + 12) = 48000;          // fsync_rate
    *(ULONG*)(s + 16) = bclk;           // bclk_rate (SSP0)
    *(ULONG*)(s + 20) = 2;              // tdm_slots
    *(ULONG*)(s + 24) = 3;              // rx_slots (stock CML + TGL both use 3; verified in
                                        //  sof-cml-tplg.bin SSP0 hw_config @0x5937)
    *(ULONG*)(s + 28) = 3;              // tx_slots
    *(ULONG*)(s + 32) = validBits;      // sample_valid_bits (match the replay blob)
    *(USHORT*)(s + 36) = slotW;         // tdm_slot_width
    *(ULONG*)(s + 40) = 1;              // mclk_direction (output)
    // clks_control: MCLK_AON (BIT8=0x100) only. NOTE: the board has a SINGLE shared
    // SSP_MCLK; adding MCLK_ES (BIT6, early-start) here reconfigures/forces that shared
    // MCLK at config time and was observed to SILENCE the SSP1 speaker. Keep AON only
    // (the value in place when the speaker was verified working). SSP0 MCLK early-start
    // experiments for the RT5682 headset must not touch the speaker's shared clock.
    // clks_control: registry-tunable via HKLM\SOFTWARE\cmlrt5682 "Ssp0ClksControl".
    // Per SOF IPC3 (src/include/ipc/dai-intel.h) the valid MCLK control is MCLK_ES
    // (BIT6=0x40), NOT the phantom bit8 0x100 used before (bit8 is unread by the fw, a
    // no-op). MCLK_ES fires at the DAI_CONFIG HW_PARAMS stage (flags bit0, already set)
    // and keeps MCLK on (SSP_CLK_MCLK_ES_REQ blocks post_stop release). Default kept at
    // 0x100 for a baseline read; set the registry to 0x40 to actually enable MCLK.
    // FINDING 2026-10-21 (CML): Ssp0ClksControl=0x40 (MCLK_ES) is what finally makes the
    // SSP0 CLOCK and the host DMA DRAIN (lpibDelta 256 stalled -> 7296 wrapping). So the
    // headset path NEEDS MCLK_ES. BUT the shared-MCLK speaker-silence caveat above is
    // unverified against 0x40 -> do NOT make it the unconditional CML default until the
    // speaker is confirmed still working with it. Even with SSP0 draining, NO audible tone
    // yet: the gap is now downstream (codec I2S/DAC/HP path or SSP0 data-pin mux), to be
    // resolved via the live-Linux regmap diff (as TGL headset was). See cml-headset-dsp-wall.
    // FINDING 2026-10-22 (Linux ftrace): CML programs SSP0 with clks_control 0x0 (and fmt
    // 0x4001). The whole MCLK_ES (0x40) saga above was a SYMPTOM of forcing fmt 0x4011 (CONT):
    // with the gated-clock fmt 0x4001 the SSP0 clocks on demand and no MCLK_ES / shared-MCLK
    // speaker conflict is needed. Default now 0x0 (Linux), still registry-tunable.
    // TGL default 0xC0 (MCLK_ES|BCLK_ES, 2026-10-28): the SSP0 clocks keep running across
    // TRIG_STOP (this path never sends HW_FREE), so the always-powered RT5682 DAC no longer
    // pops at the end of every headphone sound when BCLK/FS stopped. Verified by ear on Volta,
    // speakers unaffected there. CML default 0x40 (MCLK_ES only, 2026-10-29): the value every CML
    // headset/speaker validation ran on (hand-set on Kled); BCLK_ES not yet tested on CML.
    ULONG clksCtrl = CsSstDiagReadDword(L"Ssp0ClksControl", isTgl ? 0xC0 : 0x40);
    *(ULONG*)(s + 48) = clksCtrl;       // clks_control
    DBGPRINT("sof-dai: SSP0 MCLK-on (clks_control=0x%x)", clksCtrl);
    NTSTATUS st = CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, ReplyError, 300);
    // Tell the RT5682 stub codec driver the SSP0 MCLK is now live so its PLL-apply poll can
    // select SCLK<-PLL1 (GLB_CLK=0x2000) and lock PLL1 on the 24 MHz MCLK (headset audio).
    // Signal only on CML (TGL drives its RT5682 over I2C from tglrt5682ctl and needs no MCLK poke).
    if (NT_SUCCESS(st) && !isTgl) { CsSstPublishMclkLive(1); }
    return st;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofCompSetVolume(_In_ PCSSST_DSP Dsp, _In_ ULONG CompId, _In_ ULONG NumCh,
                      _In_reads_(NumCh) const ULONG* GainQ16, _Out_opt_ LONG* ReplyError)
{
    PAGED_CODE();
    // sof_ipc_ctrl_data (base 92) + NumCh * sof_ipc_ctrl_value_chan(8). Layout:
    //   rhdr{size,cmd,error}=12, comp_id@12, type@16, cmd@20, index@24,
    //   buffer(sof_ipc_host_buffer)=28 @28..55, num_elems@56, elems_remaining@60,
    //   msg_index@64, reserved[6]@68..91, chanv[] @92 ({channel,value} each).
    // cmd = GLB_COMP_MSG(0x5<<28) | COMP_SET_VALUE(0x001<<16) = 0x50010000;
    // type = SOF_CTRL_TYPE_VALUE_CHAN_SET(1); ctrl cmd = SOF_CTRL_CMD_VOLUME(0).
    if (NumCh == 0 || NumCh > 8) { return STATUS_INVALID_PARAMETER; }
    UCHAR msg[92 + 8 * 8];
    ULONG total = 92 + NumCh * 8;
    RtlZeroMemory(msg, total);
    ULONG* w = (ULONG*)msg;
    w[0]  = total;                      // rhdr.hdr.size
    w[1]  = 0x50010000;                 // GLB_COMP | COMP_SET_VALUE
    // w[2] rhdr.error = 0
    w[3]  = CompId;                     // comp_id
    w[4]  = 1;                          // type = VALUE_CHAN_SET
    w[5]  = 0;                          // cmd  = VOLUME
    // w[6] index = 0 ; w[7..13] buffer = 0
    w[14] = NumCh;                      // num_elems (offset 56)
    // w[15] elems_remaining = 0 ; w[16] msg_index = 0 ; w[17..22] reserved
    ULONG* chanv = (ULONG*)(msg + 92);
    for (ULONG i = 0; i < NumCh; i++) {
        chanv[i * 2 + 0] = i;              // channel index
        chanv[i * 2 + 1] = GainQ16[i];     // gain (Q.16, 0x10000 = unity)
    }
    DBGPRINT("sof-comp: SET_VALUE(volume) comp=%lu ch=%lu g0=0x%x", CompId, NumCh, GainQ16[0]);
    return CsSstSofIpcSend(Dsp, msg, total, NULL, ReplyError, 300);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofTrigger(_In_ PCSSST_DSP Dsp, _In_ ULONG CompId, _In_ ULONG TrigCmd,
                _Out_opt_ LONG* ReplyError)
{
    PAGED_CODE();
    ULONG msg[3];                       // sof_ipc_stream: hdr{size,cmd}, comp_id
    msg[0] = sizeof(msg);
    msg[1] = TrigCmd;
    msg[2] = CompId;
    DBGPRINT("sof-pcm: trigger cmd=0x%08x comp=%lu", TrigCmd, CompId);
    return CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, ReplyError, 400);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofReplay(_In_ PCSSST_DSP Dsp, _In_ PCWSTR FileName)
{
    PAGED_CODE();

    Dsp->ReplayStatus      = (ULONG)STATUS_UNSUCCESSFUL;
    Dsp->ReplayCount       = 0;
    Dsp->ReplayOk          = 0;
    Dsp->ReplayFailIndex   = 0xFFFFFFFF;
    Dsp->ReplayFailError   = 0;
    Dsp->ReplayFailReplyCmd= 0;

    PVOID buf = NULL; ULONG size = 0;
    NTSTATUS status = CsSstReadFirmware(FileName, &buf, &size);
    if (!NT_SUCCESS(status)) {
        Dsp->ReplayStatus = (ULONG)status;
        DBGPRINT("sof-replay: read %ws failed 0x%08x", FileName, status);
        return status;
    }

    const UCHAR* b = (const UCHAR*)buf;
    // Header: 'SRPL' + version + count = 12 bytes.
    if (size < 12 || b[0] != 'S' || b[1] != 'R' || b[2] != 'P' || b[3] != 'L') {
        Dsp->ReplayStatus = (ULONG)STATUS_INVALID_IMAGE_FORMAT;
        CsSstFreeFirmware(buf);
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    ULONG count = *(const ULONG*)(b + 8);
    Dsp->ReplayCount = count;

    ULONG off = 12;
    status = STATUS_SUCCESS;
    for (ULONG i = 0; i < count; i++) {
        if (off + 4 > size) { status = STATUS_INVALID_IMAGE_FORMAT; break; }
        ULONG msgLen = *(const ULONG*)(b + off); off += 4;
        if (msgLen < 8 || off + msgLen > size) { status = STATUS_INVALID_IMAGE_FORMAT; break; }

        ULONG replyCmd = 0; LONG replyErr = 0;
        NTSTATUS ts = CsSstSofIpcSend(Dsp, b + off, msgLen, &replyCmd, &replyErr, 200);
        off += msgLen;

        if (NT_SUCCESS(ts) && replyErr == 0) {
            Dsp->ReplayOk++;
        } else if (Dsp->ReplayFailIndex == 0xFFFFFFFF) {
            Dsp->ReplayFailIndex    = i;
            Dsp->ReplayFailError    = NT_SUCCESS(ts) ? replyErr : (LONG)ts;
            Dsp->ReplayFailReplyCmd = replyCmd;
            DBGPRINT("sof-replay: msg[%lu] failed send=0x%08x fwError=%d replyCmd=0x%08x",
                     i, ts, replyErr, replyCmd);
            break;   // stop at first failure (firmware state is now unknown)
        }
    }

    DBGPRINT("sof-replay: %ws count=%lu ok=%lu failIdx=%lu",
             FileName, Dsp->ReplayCount, Dsp->ReplayOk, Dsp->ReplayFailIndex);
    Dsp->ReplayStatus = (ULONG)status;
    CsSstFreeFirmware(buf);
    return status;
}

#define CSSST_SOF_TRACE_BYTES 0x10000   // 64 KB firmware log ring

// Set up the SOF firmware DMA trace: allocate a host log buffer, run the trace HDA
// stream over it, and send TRACE_DMA_PARAMS_EXT so the firmware streams its log in.
// Call AFTER firmware boot and BEFORE topology replay so dmic_set_config is captured.
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstSofTraceInit(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp) { return STATUS_INVALID_PARAMETER; }
    ULONG bytes = CSSST_SOF_TRACE_BYTES;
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
    Dsp->SofTraceVa = va; Dsp->SofTraceMdl = mdl; Dsp->SofTraceBytes = bytes;

    NTSTATUS st = CsSstHdaTracePrepare(Dsp, mdl, bytes);
    if (!NT_SUCCESS(st)) {
        IoFreeMdl(mdl); MmFreeContiguousMemorySpecifyCache(va, bytes, MmNonCached);
        Dsp->SofTraceVa = NULL; Dsp->SofTraceMdl = NULL; Dsp->SofTraceBytes = 0;
        return st;
    }

    // sof_ipc_dma_trace_params_ext (80 bytes). host_buffer.phy_addr = SOF page-table PA.
    UCHAR msg[80];
    RtlZeroMemory(msg, sizeof(msg));
    ULONG* w = (ULONG*)msg;
    w[0] = sizeof(msg);                               // hdr.size
    w[1] = 0x90030000;                                // GLB_TRACE_MSG | TRACE_DMA_PARAMS_EXT
    *(ULONG*)(msg + 8)  = 28;                          // host_buffer.hdr.size
    *(ULONG*)(msg + 12) = Dsp->SofTracePageTablePa.LowPart;  // phy_addr (page table)
    *(ULONG*)(msg + 16) = Dsp->SofTracePageCount;      // pages
    *(ULONG*)(msg + 20) = bytes;                       // size
    // reserved[3] @ 24..35
    *(ULONG*)(msg + 36) = Dsp->SofTraceStreamTag;      // stream_tag
    // timestamp_ns (u64) @ 40 = 0; reserved[8] @ 48..79
    LONG rerr = 0;
    st = CsSstSofIpcSend(Dsp, msg, sizeof(msg), NULL, &rerr, 300);
    Dsp->SofTraceError = NT_SUCCESS(st) ? rerr : (LONG)st;
    DBGPRINT("sof-trace: init st=0x%08x reply=%d tag=%lu ptPa=0x%x pages=%lu",
             st, rerr, Dsp->SofTraceStreamTag, Dsp->SofTracePageTablePa.LowPart, Dsp->SofTracePageCount);
    return st;
}

// Dump the firmware trace buffer (and the trace SD write position) to the diag registry.
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstSofTracePublish(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp || !Dsp->SofTraceVa || Dsp->SofTraceBytes == 0) { return; }
    ULONG b = Dsp->SofTraceStreamBase;
    ULONG meta[7];
    meta[0] = b ? CsSstHdaRead32(Dsp, b + HDA_SD_LPIB) : 0;   // write position
    meta[1] = Dsp->SofTraceBytes;
    meta[2] = (ULONG)Dsp->SofTraceError;
    meta[3] = Dsp->HdaPpBase ? CsSstHdaRead32(Dsp, Dsp->HdaPpBase + HDA_PP_PPCTL) : 0; // GPROCEN+PROCEN
    meta[4] = b ? CsSstHdaRead32(Dsp, b + HDA_SD_CTL) : 0;    // trace SD CTL+STS
    meta[5] = CsSstHdaRead16(Dsp, HDA_REG_GCAP);             // stream counts
    meta[6] = Dsp->HdaCapStreamBase ? CsSstHdaRead32(Dsp, Dsp->HdaCapStreamBase + HDA_SD_CTL) : 0; // DMIC SD CTL
    CsSstPublishMemDump(L"TraceMeta", meta, 7);        // lpib,size,initErr,ppctl,traceSdCtl,gcap,capSdCtl
    CsSstPublishBinary(L"SofTrace", Dsp->SofTraceVa, Dsp->SofTraceBytes);
    DBGPRINT("sof-trace: published %lu bytes, lpib=0x%x", Dsp->SofTraceBytes, meta[0]);
}

// Free the firmware-trace DMA buffers allocated by CsSstSofTraceInit / CsSstHdaTracePrepare.
// No-op when tracing was never enabled (all pointers NULL). Called from CsSstDspDestroy.
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstSofTraceCleanup(_In_opt_ PCSSST_DSP Dsp)
{
    if (!Dsp) { return; }
    if (Dsp->SofTraceMdl) { IoFreeMdl(Dsp->SofTraceMdl); Dsp->SofTraceMdl = NULL; }
    if (Dsp->SofTraceVa)  { MmFreeContiguousMemorySpecifyCache(Dsp->SofTraceVa, Dsp->SofTraceBytes, MmNonCached);
                            Dsp->SofTraceVa = NULL; }
    Dsp->SofTraceBytes = 0;
    if (Dsp->SofTraceBdl)       { MmFreeContiguousMemory(Dsp->SofTraceBdl);       Dsp->SofTraceBdl = NULL; }
    if (Dsp->SofTracePageTable) { MmFreeContiguousMemory(Dsp->SofTracePageTable); Dsp->SofTracePageTable = NULL; }
}

// sof_ipc_fw_ready field offsets within the struct (see include/sound/sof/info.h):
//   cmd_hdr{size@0, cmd@4}, dspbox_offset@8, hostbox_offset@12, dspbox_size@16,
//   hostbox_size@20, version{hdr@24, major@28, minor@30, micro@32, build@34, ...
//   abi_version@64}.
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstSofIpcReadFwReady(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();

    const ULONG mb = CAVS18_SOF_DSP_MBOX_OFFSET;

    Dsp->DiagFwReadyCmd   = CsSstDspRead32(Dsp, mb + 4);    // expect 0x70000000
    Dsp->DiagFwVerMajMin  = CsSstDspRead32(Dsp, mb + 28);   // low16 major, high16 minor
    Dsp->DiagFwVerMicBld  = CsSstDspRead32(Dsp, mb + 32);   // low16 micro, high16 build
    Dsp->DiagFwAbi        = CsSstDspRead32(Dsp, mb + 64);

    DBGPRINT("sof-ipc: fw_ready cmd=0x%08x ver=%u.%u.%u.%u abi=0x%08x",
             Dsp->DiagFwReadyCmd,
             Dsp->DiagFwVerMajMin & 0xFFFF, Dsp->DiagFwVerMajMin >> 16,
             Dsp->DiagFwVerMicBld & 0xFFFF, Dsp->DiagFwVerMicBld >> 16, Dsp->DiagFwAbi);
}

// Little-endian u32 read from a byte buffer at an offset (bounds already checked).
static __forceinline ULONG RdU32(_In_ const UCHAR* Buf, _In_ ULONG Off)
{
    ULONG v;
    RtlCopyMemory(&v, Buf + Off, sizeof(v));
    return v;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstSofParseExtManifest(_In_ PCSSST_DSP Dsp,
                         _In_reads_bytes_(FwSize) const VOID* FwData, _In_ ULONG FwSize)
{
    PAGED_CODE();

    const UCHAR* fw = (const UCHAR*)FwData;
    if (FwSize < 16 || RdU32(fw, 0) != CAVS_SOF_EXT_MANIFEST_MAGIC) {
        return;   // not SOF firmware (no "XMan" manifest)
    }

    ULONG fullSize = RdU32(fw, 4);
    ULONG hdrSize  = RdU32(fw, 8);
    if (fullSize > FwSize || hdrSize < 16 || hdrSize >= fullSize) {
        return;
    }

    // Walk the manifest elements { type@0, size@4 } for the window table.
    //   SOF_EXT_MAN_ELEM_WINDOW payload (@ elem+8) is a sof_ipc_window:
    //   ext_hdr(12) + num_windows@12 + window_elem[]@16 (24B each:
    //   hdr.size@0, type@4, id@8, flags@12, size@16, offset@20).
    for (ULONG p = hdrSize, iter = 0; iter < 32 && p + 8 <= fullSize; iter++) {
        ULONG etype = RdU32(fw, p);
        ULONG esize = RdU32(fw, p + 4);
        if (esize < 8 || p + esize > fullSize) {
            break;
        }
        if (etype == SOF_EXT_MAN_ELEM_WINDOW) {
            ULONG w = p + 8;
            if (w + 16 > fullSize) { break; }
            ULONG numWin = RdU32(fw, w + 12);
            if (numWin > 16) { numWin = 16; }
            for (ULONG i = 0; i < numWin; i++) {
                ULONG e = w + 16 + i * 24;
                if (e + 24 > fullSize) { break; }
                ULONG type = RdU32(fw, e + 4);
                ULONG id   = RdU32(fw, e + 8);
                ULONG size = RdU32(fw, e + 16);
                ULONG off  = RdU32(fw, e + 20);
                ULONG abs  = SOF_HDA_WINDOW_OFFSET(id) + off;
                switch (type) {
                case SOF_IPC_REGION_UPBOX:   Dsp->SofDspBoxOffset    = abs; Dsp->SofDspBoxSize    = size; break;
                case SOF_IPC_REGION_DOWNBOX: Dsp->SofHostBoxOffset   = abs; Dsp->SofHostBoxSize   = size; break;
                case SOF_IPC_REGION_STREAM:  Dsp->SofStreamBoxOffset = abs; Dsp->SofStreamBoxSize = size; break;
                default: break;
                }
            }
            break;
        }
        p += esize;
    }

    DBGPRINT("sof-ipc: ext-manifest boxes dsp(up)=0x%x/%u host(down)=0x%x/%u stream=0x%x/%u",
             Dsp->SofDspBoxOffset, Dsp->SofDspBoxSize,
             Dsp->SofHostBoxOffset, Dsp->SofHostBoxSize,
             Dsp->SofStreamBoxOffset, Dsp->SofStreamBoxSize);
}
