/*++
    dsp/sof_ipc.h - SOF (Sound Open Firmware) IPC transport for cAVS 1.8.

    On platforms whose CSE accepts the SOF community signing key (e.g. the Comet
    Lake Chromebook), the DSP runs SOF firmware, which speaks the SOF IPC protocol
    over the CNL host<->DSP registers (dsp/cavs18_regs.h) and an SRAM mailbox -
    distinct from the AVS IPC (dsp/sst_ipc.*) used by the stock AVS firmware.

    This is the start of that backend. First milestone: catch the firmware's
    unsolicited boot notification (FW_READY), which proves two-way host<->firmware
    communication and is the gateway to pipeline/module IPC.

    Protocol facts are transcribed from the Linux SOF driver (sound/soc/sof,
    BSD-3-Clause host code + the register layout) as a specification.
--*/
#ifndef _CSSST_SOF_IPC_H_
#define _CSSST_SOF_IPC_H_

#include "sst_dsp.h"
#include "cavs18_regs.h"

EXTERN_C_START

// --- SOF IPC protocol constants (spec: include/sound/sof/*) -----------------
// Global command glb-type field (bits [31:28]) + cmd-type field (bits [23:16]).
#define SOF_IPC_GLB_TYPE_SHIFT     28
#define SOF_IPC_CMD_TYPE_SHIFT     16
#define SOF_IPC_GLB_REPLY          (0x1u << SOF_IPC_GLB_TYPE_SHIFT)  // reply to a host request
#define SOF_IPC_GLB_PM_MSG         (0x4u << SOF_IPC_GLB_TYPE_SHIFT)  // power-management
#define SOF_IPC_FW_READY           (0x7u << SOF_IPC_GLB_TYPE_SHIFT)  // DSP->host boot msg
#define SOF_IPC_PM_CTX_SIZE        (0x3u << SOF_IPC_CMD_TYPE_SHIFT)  // read-only ctx-size query

// Extended-data block types (sof_ipc_ext_data), appended after fw_ready.
#define SOF_IPC_EXT_WINDOW         1
// SOF firmware extended-manifest ("XMan") element type carrying the window table.
#define SOF_EXT_MAN_ELEM_WINDOW    1

// Memory-window region types (sof_ipc_region).
#define SOF_IPC_REGION_DOWNBOX     0   // host->DSP mailbox  -> host_box
#define SOF_IPC_REGION_UPBOX       1   // DSP->host mailbox  -> dsp_box
#define SOF_IPC_REGION_TRACE       2
#define SOF_IPC_REGION_DEBUG       3
#define SOF_IPC_REGION_STREAM      4
#define SOF_IPC_REGION_REGS        5
#define SOF_IPC_REGION_EXCEPTION   6

// SRAM window base for a given window id (cAVS/HDA): SRAM0 + id * window size.
#define SOF_HDA_WINDOW_OFFSET(id)  (CAVS18_SRAM0_BASE + (id) * CAVS18_SRAM_WINDOW_SZ)

// Wait for the booted SOF firmware to post its first DSP->host notification
// (the boot/FW_READY message) on HIPCTDR, snapshot it into Dsp->DiagIpc*, and
// acknowledge it (clear HIPCTDR BUSY, set HIPCTDA DONE). PASSIVE_LEVEL.
NTSTATUS CsSstSofIpcWaitFwReady(_In_ PCSSST_DSP Dsp, _In_ ULONG TimeoutMs);

// Read the sof_ipc_fw_ready struct from the DSP outbox mailbox: fw command +
// version + ABI. Call after CsSstSofIpcWaitFwReady. PASSIVE_LEVEL.
VOID CsSstSofIpcReadFwReady(_In_ PCSSST_DSP Dsp);

// Service pending DSP->host notifications (runtime). The SOF firmware posts
// messages on HIPCTDR with BUSY and BLOCKS until the host acknowledges (clear
// HIPCTDR BUSY, set HIPCTDA DONE). On cAVS 1.8 we have no DSP->host ISR, so the
// stream timer polls this each tick to keep the firmware's notification channel
// (and thus the pipeline) unblocked. Safe at <= DISPATCH_LEVEL. Returns the
// number of notifications acknowledged.
ULONG CsSstSofServiceNotify(_In_ PCSSST_DSP Dsp);

// Parse the SOF firmware's "XMan" extended manifest (from the firmware image) for
// the memory-window table and fill the DSP/host/stream mailbox (box) offsets. SOF
// carries this in the manifest, not the runtime mailbox. No-op for non-SOF images.
VOID CsSstSofParseExtManifest(_In_ PCSSST_DSP Dsp,
                             _In_reads_bytes_(FwSize) const VOID* FwData, _In_ ULONG FwSize);

// Send a host->DSP IPC3 message (written to host_box, doorbell HIPCIDR BUSY) and
// wait for the DSP to complete it (HIPCIDA DONE), then read the reply header from
// host_box: *ReplyCmd = reply command dword, *ReplyError = firmware error code.
// PASSIVE_LEVEL. Requires CsSstSofParseExtManifest to have resolved host_box.
NTSTATUS CsSstSofIpcSend(_In_ PCSSST_DSP Dsp,
                         _In_reads_bytes_(MsgSize) const VOID* Msg, _In_ ULONG MsgSize,
                         _Out_opt_ ULONG* ReplyCmd, _Out_opt_ LONG* ReplyError,
                         _In_ ULONG TimeoutMs, _Out_opt_ ULONG* PcmPositionOffset = NULL);

// Read an offline-generated IPC3 "replay" blob ('SRPL' | ver | count | [size,msg]*)
// and send each message to the DSP, recording how many the firmware accepted and
// the first failure into Dsp->Replay*. This drives topology (pipeline) construction
// from the pre-parsed board .tplg. PASSIVE_LEVEL.
NTSTATUS CsSstSofReplay(_In_ PCSSST_DSP Dsp, _In_ PCWSTR FileName);

// Send STREAM PCM_PARAMS for a host component: binds the HDA host DMA stream
// (StreamTag) + ring buffer to the host copier and sets the stream format.
// Direction: 0 = PLAYBACK, 1 = CAPTURE (SOF_IPC_STREAM_*).
NTSTATUS CsSstSofPcmParams(_In_ PCSSST_DSP Dsp, _In_ ULONG CompId, _In_ ULONG StreamTag,
                           _In_ ULONG BufPhysLow, _In_ ULONG Pages, _In_ ULONG Size,
                           _In_ ULONG HostPeriodBytes, _In_ ULONG Rate, _In_ ULONG Channels,
                           _In_ ULONG FrameFmt, _In_ ULONG ValidBytes, _In_ ULONG ContainerBytes,
                           _In_ ULONG Direction, _Out_opt_ LONG* ReplyError);

// Send the board DMIC0 DAI_CONFIG (216-byte sof_ipc_dai_config with DMIC params +
// pdm[4]) with the stage flag (NONE/HW_PARAMS/HW_FREE). Starts/stops the DMIC PDM
// clocks at stream start/stop, analogous to CsSstSofDaiConfigSsp0 for the SSP.
NTSTATUS CsSstSofDmicDaiConfig(_In_ PCSSST_DSP Dsp, _In_ ULONG Flags, _Out_opt_ LONG* ReplyError);

// Send a STREAM trigger (SOF_IPC_STREAM_TRIG_*) for a component.
#define CSSST_SOF_TRIG_START 0x60040000
#define CSSST_SOF_TRIG_STOP  0x60050000
// SOF_IPC_STREAM_PCM_FREE: frees the PCM (host DMA binding + runtime params) on the
// DSP. Required on stop so a subsequent PCM_PARAMS on the same component is accepted;
// without it only the first stream after a bring-up plays and restarts are silent.
// Same sof_ipc_stream message shape as the triggers, so it routes via CsSstSofTrigger.
#define CSSST_SOF_PCM_FREE   0x60030000
NTSTATUS CsSstSofTrigger(_In_ PCSSST_DSP Dsp, _In_ ULONG CompId, _In_ ULONG TrigCmd,
                         _Out_opt_ LONG* ReplyError);

// Set a volume (PGA) component's per-channel gain at runtime via COMP_SET_VALUE
// (SOF_CTRL_CMD_VOLUME). GainQ16[i] is linear Q.16 (0x10000 = unity / 0 dB); the
// firmware clamps each to the component's [min,max] from COMP_NEW.
NTSTATUS CsSstSofCompSetVolume(_In_ PCSSST_DSP Dsp, _In_ ULONG CompId, _In_ ULONG NumCh,
                               _In_reads_(NumCh) const ULONG* GainQ16, _Out_opt_ LONG* ReplyError);

// SOF DAI_CONFIG flag "cmd" (stage): NONE at topology load; HW_PARAMS actually
// starts the SSP clocks at stream start; HW_FREE stops them.
#define CSSST_SOF_DAI_FLAGS_NONE       0
#define CSSST_SOF_DAI_FLAGS_HW_PARAMS  1
#define CSSST_SOF_DAI_FLAGS_HW_FREE    2
// HDA link DAI (HDMI/DP display audio): Flags = stage (+ quirk bits), LinkDmaCh = the link
// DMA channel (stream tag - 1) at HW_PARAMS, 0xFFFFFFFF at HW_FREE.
#define CSSST_SOF_DAI_FLAGS_HDA_START  0x11   // HW_PARAMS | 2-step-stop quirk (Linux hw_params)
NTSTATUS CsSstSofDaiConfigHda(_In_ PCSSST_DSP Dsp, _In_ ULONG DaiIndex, _In_ ULONG Flags,
                              _In_ ULONG LinkDmaCh, _Out_opt_ LONG* ReplyError);
// Send the board SSP1 DAI_CONFIG (I2S 48 kHz -> MAX98357A speaker) with the stage flag.
NTSTATUS CsSstSofDaiConfigSsp0(_In_ PCSSST_DSP Dsp, _In_ ULONG Flags, _Out_opt_ LONG* ReplyError);
// Tiger Lake speaker DAI: SSP1 -> 2x MAX98373 TDM (DSP_B, bclk 12.288M, 8x32-bit).
NTSTATUS CsSstSofDaiConfigSsp1Tgl(_In_ PCSSST_DSP Dsp, _In_ ULONG Flags, _Out_opt_ LONG* ReplyError);

// Enable the SSP0 MCLK output (no stream) so the RT5682 headset codec gets a clock
// and its clock-starved register core revives. Uses clks_control MCLK_AON.
NTSTATUS CsSstSofDaiSsp0MclkOn(_In_ PCSSST_DSP Dsp, _Out_opt_ LONG* ReplyError);

EXTERN_C_END

#endif // _CSSST_SOF_IPC_H_
