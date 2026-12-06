/*++
    dsp/sst_dsp.h - Intel cAVS audio DSP core.

    Platform-agnostic front end: a per-platform ops table + descriptor selects
    the backend - cAVS 1.8 (Comet Lake) or cAVS 2.0 (Tiger Lake). The cAVS 1.5
    (Skylake/Kaby Lake/Apollo Lake) backend is the original reference
    implementation, superseded and not bound by any INF.
--*/
#ifndef _CSSST_DSP_H_
#define _CSSST_DSP_H_

#include "common.h"
#include <ksmedia.h>

EXTERN_C_START

typedef struct _CSSST_DSP CSSST_DSP, *PCSSST_DSP;

// Lifecycle ops a DSP backend implements. Expanded as bring-up proceeds
// (IPC send/recv, pipeline create/bind, etc.).
typedef struct _CSSST_DSP_OPS {
    PCSTR     Name;
    NTSTATUS (*PowerUp)(_In_ PCSSST_DSP Dsp);
    NTSTATUS (*LoadBaseFirmware)(_In_ PCSSST_DSP Dsp);
    NTSTATUS (*PowerDown)(_In_ PCSSST_DSP Dsp);
} CSSST_DSP_OPS, *PCSSST_DSP_OPS;

typedef struct _CSSST_PLATFORM_DESC {
    CSSST_PLATFORM       Platform;
    USHORT               DeviceId;      // PCI device id
    PCSTR                Name;
    PCWSTR               BaseFirmware;  // firmware file name
    ULONG                NumCores;      // DSP cores (verify per platform)
    ULONG                SramBase;      // SRAM window base, offset into DSP BAR
    ULONG                SramWindowSize;
    const CSSST_DSP_OPS* Ops;
} CSSST_PLATFORM_DESC, *PCSSST_PLATFORM_DESC;

// Display-codec pin complexes tracked (Tiger Lake: 9 ports, nodes 0x04, 0x06, 0x08, 0x0A-0x0F).
#define CSSST_HDMI_MAX_PINS 9

struct _CSSST_DSP {
    PVOID                      Adapter;    // PCSSST_ADAPTER (void: avoid circular include)
    const CSSST_PLATFORM_DESC* Platform;
    PVOID                      BarBase;    // mapped DSP MMIO (PCI BAR4)
    ULONG                      BarLength;
    PVOID                      HdaBarBase; // mapped HDA controller MMIO (PCI BAR0)
    ULONG                      HdaBarLength;

    // CL-DMA buffers (allocated during firmware load)
    PVOID                      ClData;     // firmware staging buffer VA (contiguous)
    PHYSICAL_ADDRESS           ClDataPa;
    ULONG                      ClDataSize;
    PVOID                      ClBdl;      // buffer descriptor list VA (contiguous)
    PHYSICAL_ADDRESS           ClBdlPa;

    ULONG                      LastAdspcs;  // ADSPCS after power-up (for diagnostics)

    // cAVS 1.8 HDA output-stream code loader (BAR0). Discovered/allocated during
    // the cAVS 1.8 base-firmware load; see dsp/hda_stream.cpp.
    ULONG                      HdaGcap;        // cached GCAP
    ULONG                      HdaStreamIndex; // global stream descriptor index
    ULONG                      HdaStreamBase;  // SD block offset on BAR0
    ULONG                      HdaStreamTag;   // HD-Audio stream tag (1-based)
    ULONG                      HdaSpbBase;     // SPB capability offset on BAR0 (0=none)
    ULONG                      HdaPpBase;      // PP (processing pipe) cap offset (0=none)
    ULONG                      HdaMlBase;      // ML (multi-link) cap offset (0=none)

    // Display-audio (HDMI/DP) codec on HD-Audio link 0 - see dsp/hda_codec.cpp.
    BOOLEAN                    HdmiCodecReady; // codec found + initialized
    BOOLEAN                    HdmiCodecSeen;  // codec has reported on link 0 (STATESTS) at least once
    ULONG                      HdmiVendorId;
    UCHAR                      HdmiVendorNid;  // Intel vendor-verb node (0x08 on KBL/CML, 0x02 on TGL)
    UCHAR                      HdmiCvtNid[4];  // audio output converters, in connection-list order
    ULONG                      HdmiNumCvts;
    UCHAR                      HdmiPinNid[CSSST_HDMI_MAX_PINS];  // digital pin complexes
    ULONG                      HdmiNumPins;
    UCHAR                      HdmiPinDevs[CSSST_HDMI_MAX_PINS]; // device-list entries per pin (MST), >= 1
    // Connected sink (from the last presence scan): pin, device entry, ELD fields.
    BOOLEAN                    HdmiConnected;
    UCHAR                      HdmiActivePin;
    UCHAR                      HdmiActiveDev;
    UCHAR                      HdmiConnType;   // ELD conn_type: 0 = HDMI, 1 = DisplayPort
    UCHAR                      HdmiSpkAlloc;   // ELD speaker allocation
    UCHAR                      HdmiEld[64];    // ELD bytes as read (baseline block)
    ULONG                      HdmiEldSize;
    ULONG64                    HdmiPresenceSig; // presence bits of every pin/device entry at the last scan
    BOOLEAN                    HdmiMonitorOk;   // Windows has the ELD's display attached (watcher)
    ULONG                      HdmiGainQ16[2];  // HDMI PGA gain (Q.16, per ch), applied at stream start
    KMUTEX                     HdmiLock;       // serializes display-codec verb sequences (PASSIVE)
    // HDMI playback: host output SD (DSP side) + the same-index link DMA (PPLC) that carries
    // the DSP output over the HD-Audio link to the display codec. Host and link share the tag.
    BOOLEAN                    HdmiStreamActive;
    UCHAR                      HdmiStreamCvt;  // converter nid driving the active stream
    ULONG                      HdaHdmiStreamIndex;
    ULONG                      HdaHdmiStreamBase;
    ULONG                      HdaHdmiStreamTag;
    ULONG                      HdaHdmiLinkBase; // PPLC block of HdaHdmiStreamIndex
    PVOID                      HdaHdmiBdl;
    PHYSICAL_ADDRESS           HdaHdmiBdlPa;
    PVOID                      HdaHdmiPageTable;
    PHYSICAL_ADDRESS           HdaHdmiPageTablePa;
    ULONG                      HdaHdmiPageCount;
    LONG                       DiagHdmiPcmErr;  // last stream start: PCM_PARAMS / DAI_CONFIG / trigger
    LONG                       DiagHdmiDaiErr;
    LONG                       DiagHdmiTrigErr;
    PVOID                      HdaFwBuf;       // firmware DMA buffer VA (contiguous)
    PHYSICAL_ADDRESS           HdaFwBufPa;
    ULONG                      HdaFwBufSize;
    PVOID                      HdaBdl;         // BDL VA (contiguous)
    PHYSICAL_ADDRESS           HdaBdlPa;
    PVOID                      HdaPageTable;   // SOF host-buffer page table VA (<4GB)
    PHYSICAL_ADDRESS           HdaPageTablePa;
    ULONG                      HdaPageCount;   // pages described in the page table

    // Capture (DMIC) HDA INPUT stream - separate from the output stream above so
    // playback + capture can run simultaneously (duplex).
    ULONG                      HdaCapStreamIndex; // input stream descriptor index (0)
    ULONG                      HdaCapStreamBase;  // input SD block offset on BAR0
    ULONG                      HdaCapStreamTag;   // HD-Audio stream tag for capture (2)
    PVOID                      HdaCapBdl;         // capture BDL VA (contiguous)
    PHYSICAL_ADDRESS           HdaCapBdlPa;
    PVOID                      HdaCapPageTable;   // capture SOF page table VA (<4GB)
    PHYSICAL_ADDRESS           HdaCapPageTablePa;
    ULONG                      HdaCapPageCount;
    ULONG                      DiagCapLpib;       // last capture-stream SD_LPIB sample
    ULONG                      DiagCapLpibDelta;  // wrap-aware LPIB delta (liveness)
    ULONG                      DiagCapSdCtl;      // capture SD_CTL (RUN/status) snapshot
    // Private DSP-side 4ch capture buffer. The DMIC DAI runs 4 channels (2 PDM
    // controllers) but Windows opens the mic at 2ch, so the HDA input DMA targets this
    // private buffer and CsSstDspCaptureReduce() mixes 4ch->2ch into the WaveRT buffer.
    PVOID                      CapPrivVa;         // private 4ch capture buffer VA (contiguous)
    PMDL                       CapPrivMdl;        // MDL describing CapPrivVa (for PrepareMdl)
    ULONG                      CapPrivBytes;      // size of CapPrivVa (4ch)
    ULONG                      CapDspChannels;    // DSP capture channel count (4)
    ULONG                      CapDstChannels;    // channels presented to Windows (2)
    ULONG                      CapContainerBytes; // bytes per sample (2 for s16)
    ULONG                      CapturePolls, CaptureMoves, CaptureLastLpib;
    ULONG                      CapReducePos;      // last reduced byte offset in CapPrivVa
    ULONG                      CapGainRef;        // DMIC capture gain reference at 0 dB / slider 100%
                                                  // (the SOF DMIC pipeline has no PGA and its s32->s16
                                                  // host-comp conversion is very quiet, so we boost in
                                                  // the 4ch->2ch reduce). Registry DmicCaptureGain.
    ULONG                      CapGainQ16;        // effective capture gain (Q.16) = CapGainRef scaled by
                                                  // the mic volume node's dB level; what the reduce applies.
    LONG                       CapVolDb;          // mic volume-node level (1/65536 dB, 0 = 0 dB = full).
    BOOLEAN                    CapMuted;          // mic mute-node state (reduce emits silence when set).
    // Per mic endpoint ([0] Microphone Array, [1] headset Microphone): the Windows volume/mute
    // node values. CapVolDb/CapMuted above are loaded from the active capture's endpoint.
    LONG                       CapVolDbEp[2];
    BOOLEAN                    CapMutedEp[2];
    BOOLEAN                    FirstCaptureDone;  // the first DMIC capture after boot has a DC-offset
                                                  // settling transient (HPF step) that decays ~300ms;
    ULONG                      CapRampTotal;      // fade it out only on that first capture. Ramp
    ULONG                      CapRampLeft;       // 0..1 over CapRampTotal frames; Left counts down.
    ULONG                      CapRampHold;       // frames held at 0 BEFORE the ramp (headset-mic codec power-up)
    // SOF firmware DMA trace (mtrace): a host buffer the firmware streams its log into,
    // via a dedicated HDA input stream (SD index 1 / tag 3). Decoded offline with the .ldc.
    PVOID                      SofTraceVa;        // trace buffer VA (non-cached contiguous)
    PMDL                       SofTraceMdl;
    ULONG                      SofTraceBytes;
    PVOID                      SofTraceBdl;       // trace BDL VA
    PHYSICAL_ADDRESS           SofTraceBdlPa;
    PVOID                      SofTracePageTable; // SOF host-buffer page table VA (<4GB)
    PHYSICAL_ADDRESS           SofTracePageTablePa;
    ULONG                      SofTracePageCount;
    ULONG                      SofTraceStreamBase;// trace SD block offset on BAR0
    ULONG                      SofTraceStreamTag; // HDA stream tag for trace (3)
    LONG                       SofTraceError;     // TRACE_DMA_PARAMS_EXT reply error
    // Headset SSP0 CLOCK stream: a silent, continuously-running playback stream on the
    // headset pipeline (host comp 6 -> SSP0) whose only purpose is to power up SSP0's
    // clock domain so the DSP actually drives the 24 MHz MCLK to the RT5682 codec (a bare
    // DAI_CONFIG doesn't run the clock). Uses a dedicated 2nd output SD (index iss+1,
    // tag 2 per the cAVS tag=SD_index+1 rule).
    ULONG                      HdaHsStreamIndex;
    ULONG                      HdaHsStreamBase;
    ULONG                      HdaHsStreamTag;
    PVOID                      HdaHsVa;           // silent buffer VA (contiguous)
    PMDL                       HdaHsMdl;
    ULONG                      HdaHsBytes;
    PVOID                      HdaHsBdl;
    PHYSICAL_ADDRESS           HdaHsBdlPa;
    PVOID                      HdaHsPageTable;
    PHYSICAL_ADDRESS           HdaHsPageTablePa;
    ULONG                      HdaHsPageCount;
    BOOLEAN                    HeadsetClockActive;
    LONG                       HsPcmError;        // headset PCM_PARAMS reply error
    LONG                       HsDaiError;        // headset SSP0 DAI_CONFIG reply error
    LONG                       HsTrigError;       // headset TRIG_START reply error

    // Bring-up staging + diagnostics (set by driver.cpp / filled during load).
    ULONG                      BringupStopStage; // 0 = run to completion
    ULONG                      BootStage;        // furthest stage reached
    ULONG                      DiagHipcida;      // purge-ack register snapshot
    ULONG                      DiagRomStatus;    // FW status after ROM init
    ULONG                      DiagFwStatus;     // FW status after fw boot
    ULONG                      DiagErrorCode;    // FW error-code register (SRAM0+4)
    ULONG                      DiagSdLpib;       // HDA stream link position (bytes DMA'd)
    ULONG                      DiagSdCtlSts;     // HDA SD_CTL(+STS) after transfer

    // SOF IPC (cAVS 1.8 / CNL): the booted SOF firmware posts an unsolicited boot
    // notification (FW_READY) over the DSP->host IPC. See dsp/sof_ipc.cpp.
    BOOLEAN                    FwReadyReceived;  // a DSP->host boot notification was seen
    ULONG                      DiagIpcPrimary;   // HIPCTDR snapshot of that message
    ULONG                      DiagIpcExt;       // HIPCTDD (extension) snapshot

    // Parsed sof_ipc_fw_ready struct (read from the DSP outbox mailbox).
    ULONG                      SofDspBoxOffset;  // DSP->host mailbox (UPBOX), notifications
    ULONG                      SofHostBoxOffset; // host->DSP mailbox (DOWNBOX), requests+replies
    ULONG                      SofDspBoxSize;
    ULONG                      SofHostBoxSize;
    ULONG                      SofStreamBoxOffset; // stream/position mailbox (STREAM)
    ULONG                      SofStreamBoxSize;
    // First host->DSP IPC3 round-trip probe (PM_CTX_SIZE).
    ULONG                      DiagIpcTestStatus;  // NTSTATUS of the send
    ULONG                      DiagIpcTestReplyCmd;// reply command dword
    LONG                       DiagIpcTestError;   // firmware error code in the reply

    // SOF topology (.tplg) inventory, parsed from the board topology file.
    ULONG                      TplgStatus;         // NTSTATUS of the parse
    ULONG                      TplgSize;           // topology file size
    ULONG                      TplgWidgets;        // total DAPM widgets
    ULONG                      TplgPcms;           // total PCM devices
    ULONG                      TplgDaiLinks;       // total backend DAI links
    ULONG                      TplgGraphs;         // total graph routes

    // SOF topology IPC replay (offline pre-parse -> replay).
    ULONG                      ReplayStatus;       // NTSTATUS of the replay
    ULONG                      ReplayCount;        // messages in the blob
    ULONG                      ReplayOk;           // messages the firmware accepted (error 0)
    ULONG                      ReplayFailIndex;    // index of first failing message (0xFFFFFFFF = none)
    LONG                       ReplayFailError;    // firmware error of the first failure
    ULONG                      ReplayFailReplyCmd; // reply command of the first failure

    // Stream start (test tone): HDA audio stream + PCM_PARAMS + trigger.
    ULONG                      StreamHdaStatus;    // HDA audio-stream prepare status
    LONG                       StreamPcmError;     // PCM_PARAMS firmware error
    LONG                       StreamTrigError;    // TRIG_START firmware error
    LONG                       StreamPcmFreeError; // PCM_FREE firmware error (stream stop)
    // DMIC capture stream errors/diagnostics.
    LONG                       CapPcmError;        // capture PCM_PARAMS firmware error
    LONG                       CapDaiError;        // DMIC DAI_CONFIG firmware error
    LONG                       CapTrigError;       // capture TRIG_START firmware error
    LONG                       CapPcmFreeError;    // capture PCM_FREE firmware error
    ULONG                      DiagReinitCount;    // times the DSP was re-initialized on wake
    ULONG                      DiagReinitGcap;     // HDA GCAP at re-init (0xFFFF => PCI fn in D3)
    ULONG                      DiagReinitStatus;   // last re-init LoadBaseFirmware NTSTATUS
    ULONG                      SpeakerGainQ16[2];  // last-applied speaker PGA gain (Q.16, per ch)
    ULONG                      HeadsetGainQ16[2];  // last-applied headset PGA gain (Q.16, per ch)
    ULONG                      StreamState;        // 0 none, 1 prepared, 2 params ok, 3 running
    ULONG                      SofPosnOffset;      // DSP stream-position mailbox offset (BAR4)
    ULONG                      DiagHostPosn;       // host DMA position (bytes) - DSP consuming
    ULONG                      DiagDaiPosn;        // DAI (SSP0) position (bytes) - clocking out
    // Second (later) position sample + liveness fields, to tell "struct never
    // updated" from "DAI genuinely not clocking". Sampled ~400 ms after START.
    ULONG                      DiagHostPosn2;      // host_posn at the later sample
    ULONG                      DiagDaiPosn2;       // dai_posn at the later sample
    ULONG                      DiagCompPosn;       // comp_posn (pipeline component position)
    ULONG                      DiagPosnWallHz;     // wallclock_hz from the posn struct
    ULONG                      DiagPosnWall0;      // wallclock (low32) at first sample
    ULONG                      DiagPosnWall1;      // wallclock (low32) at later sample
    ULONG                      DiagStreamRate;     // negotiated rate (Hz)
    ULONG                      DiagStreamChBits;   // (channels<<16)|bits
    ULONG                      DiagStreamFrameFmt; // SOF frame_fmt sent in PCM_PARAMS
    ULONG                      DiagStreamLpib0;    // HDA LPIB first of the tight liveness pair
    ULONG                      DiagLpibDelta;      // wrap-aware LPIB advance over ~20ms (>0 = flowing)
    ULONG                      DiagStreamLpib;     // HDA host-stream LPIB after start (DMA pos)
    ULONG                      DiagStreamCtl;      // HDA SD_CTL|STS after start
    ULONG                      DiagNotifyCount;    // DSP->host notifications acknowledged
    ULONG                      DiagFwPanic;        // last panic HIPCTDR, if any
    ULONG                      DiagHostPosn3;      // host_posn after servicing notifications
    ULONG                      DiagDaiPosn3;       // dai_posn after servicing notifications

    BOOLEAN                    PujSpeakerReady;
    BOOLEAN                    PlaybackReady;      // SOF playback pipeline built + ready for a stream
    BOOLEAN                    ReinitPending;      // DSP powered down in Modern Standby; re-init at next stream start
    BOOLEAN                    StreamActive;       // a WaveRT render stream is currently bound/running
    BOOLEAN                    StreamIsHeadset;    // the active render stream is routed to the SSP0 headset (comp 6)
    BOOLEAN                    CaptureIsHeadsetMic; // the active capture stream is the RT5682 mic on SSP0 (comp 16)
    // One DSP capture pipeline: a capture stream that starts while another holds it waits here
    // (an opaque WaveRT stream pointer) and is started when the owner stops (minwavert.cpp).
    PVOID                      CapturePending;
    PVOID                      CaptureOwner;       // WaveRT stream whose buffer the capture feeds
    // Serializes firmware reload and host mailbox transactions, including replay during reload.
    KMUTEX                     FirmwareLock;
    volatile LONG              NotifyInProgress;
    KMUTEX                     CapLock;            // guards CaptureActive/CapturePending handover
    KSPIN_LOCK                 CapDataLock;        // guards CaptureOwner vs the timer-DPC data copy
    BOOLEAN                    CaptureActive;      // a WaveRT DMIC capture stream is bound/running
    LONG                       StreamDaiError;     // DAI_CONFIG(HW_PARAMS) firmware error at stream start
    ULONG                      DiagFwReadyCmd;   // fw_ready cmd (expect 0x70000000)
    ULONG                      DiagFwVerMajMin;  // low16 = major, high16 = minor
    ULONG                      DiagFwVerMicBld;  // low16 = micro, high16 = build
    ULONG                      DiagFwAbi;        // SOF ABI version
    LONG                       DiagSsp0MclkErr;  // SSP0 MCLK-on DAI_CONFIG reply error

    // Interrupt-driven IPC (set up when an interrupt resource is present)
    PINTERRUPTSYNC             InterruptSync;
    BOOLEAN                    InterruptActive;
    KEVENT                     BootEvent;   // signaled by the ISR/DPC on FW_READY
    KDPC                       IpcDpc;      // defers event signaling out of the ISR
    volatile LONG              FwReadyFlag; // ISR -> DPC handoff
};

// --- DSP MMIO accessors (offsets relative to the DSP BAR) -------------------
__forceinline ULONG CsSstDspRead32(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG*)((PUCHAR)Dsp->BarBase + Offset));
}
__forceinline VOID CsSstDspWrite32(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset, _In_ ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG*)((PUCHAR)Dsp->BarBase + Offset), Value);
}
__forceinline VOID CsSstDspUpdateBits(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset,
                                      _In_ ULONG Mask, _In_ ULONG Value)
{
    ULONG v = CsSstDspRead32(Dsp, Offset);
    v = (v & ~Mask) | (Value & Mask);
    CsSstDspWrite32(Dsp, Offset, v);
}

// --- HDA controller MMIO accessors (offsets relative to the HDA BAR = BAR0) -
__forceinline ULONG CsSstHdaRead32(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG*)((PUCHAR)Dsp->HdaBarBase + Offset));
}
__forceinline VOID CsSstHdaWrite32(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset, _In_ ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG*)((PUCHAR)Dsp->HdaBarBase + Offset), Value);
}
__forceinline USHORT CsSstHdaRead16(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset)
{
    return READ_REGISTER_USHORT((volatile USHORT*)((PUCHAR)Dsp->HdaBarBase + Offset));
}
__forceinline VOID CsSstHdaWrite16(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset, _In_ USHORT Value)
{
    WRITE_REGISTER_USHORT((volatile USHORT*)((PUCHAR)Dsp->HdaBarBase + Offset), Value);
}
__forceinline UCHAR CsSstHdaRead8(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset)
{
    return READ_REGISTER_UCHAR((volatile UCHAR*)((PUCHAR)Dsp->HdaBarBase + Offset));
}
__forceinline VOID CsSstHdaWrite8(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset, _In_ UCHAR Value)
{
    WRITE_REGISTER_UCHAR((volatile UCHAR*)((PUCHAR)Dsp->HdaBarBase + Offset), Value);
}
__forceinline VOID CsSstHdaUpdateBits32(_In_ PCSSST_DSP Dsp, _In_ ULONG Offset,
                                        _In_ ULONG Mask, _In_ ULONG Value)
{
    ULONG v = CsSstHdaRead32(Dsp, Offset);
    v = (v & ~Mask) | (Value & Mask);
    CsSstHdaWrite32(Dsp, Offset, v);
}

// Platform descriptor for a PCI device id, or NULL if unsupported.
const CSSST_PLATFORM_DESC* CsSstFindPlatform(_In_ USHORT DeviceId);

// --- firmware file + CL-DMA (dsp/fw_load.cpp, dsp/cldma.cpp) ----------------
NTSTATUS CsSstReadFirmware(_In_ PCWSTR FileName, _Outptr_result_bytebuffer_(*Size) PVOID* Data,
                           _Out_ ULONG* Size);
VOID     CsSstFreeFirmware(_In_opt_ PVOID Data);

NTSTATUS CsSstCldmaPrepare(_In_ PCSSST_DSP Dsp, _In_ ULONG DataSize);
NTSTATUS CsSstCldmaTransfer(_In_ PCSSST_DSP Dsp, _In_reads_bytes_(Size) const VOID* FwData,
                            _In_ ULONG Size);
VOID     CsSstCldmaStop(_In_ PCSSST_DSP Dsp);
VOID     CsSstCldmaCleanup(_In_ PCSSST_DSP Dsp);

// --- cAVS 1.8 HDA output-stream code loader (dsp/hda_stream.cpp) -------------
// Bring the HDA controller (BAR0) out of reset and cache GCAP + SPB capability.
NTSTATUS CsSstHdaControllerInit(_In_ PCSSST_DSP Dsp);
// Allocate the firmware DMA buffer + BDL and program an output stream descriptor
// for the code load (stream stays stopped; call CsSstHdaCodeLoaderRun to start).
NTSTATUS CsSstHdaCodeLoaderPrepare(_In_ PCSSST_DSP Dsp, _In_ ULONG DataSize);
// Copy the firmware blob into the DMA buffer (before starting the stream).
NTSTATUS CsSstHdaCodeLoaderCopy(_In_ PCSSST_DSP Dsp,
                                _In_reads_bytes_(Size) const VOID* FwData, _In_ ULONG Size);
VOID     CsSstHdaCodeLoaderRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable);
VOID     CsSstHdaCodeLoaderCleanup(_In_ PCSSST_DSP Dsp);

// Prepare a cyclic HDA output DMA stream carrying a test tone (16-bit stereo
// 48 kHz), routed to the DSP (PROCEN). Fills Dsp->Hda* with the buffer + stream.
// Returns the buffer physical address + the chosen stream tag for PCM_PARAMS.
NTSTATUS CsSstHdaAudioPrepare(_In_ PCSSST_DSP Dsp, _In_ ULONG PeriodBytes, _In_ ULONG NumPeriods);
VOID     CsSstHdaAudioRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable);
// Program a cyclic HDA output DMA stream over a caller-owned (WaveRT) buffer MDL,
// routed to the DSP. The data buffer is the MDL's pages (not freed by cleanup);
// only the BDL is allocated here. SdFormat is the HDA stream format word.
NTSTATUS CsSstHdaAudioPrepareMdl(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                                 _In_ ULONG PeriodBytes, _In_ USHORT SdFormat);

// Capture equivalents on a dedicated HDA INPUT stream (Dsp->HdaCap*). PrepareMdl
// builds the BDL + SOF page table over the WaveRT capture buffer MDL and programs the
// input SD; Run starts/stops the input DMA; Cleanup frees the BDL/page table + clears
// PROCEN; Lpib samples the capture SD_LPIB (into DiagCapLpib) for liveness.
NTSTATUS CsSstHdaCapturePrepareMdl(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                                   _In_ ULONG PeriodBytes, _In_ USHORT SdFormat);
VOID     CsSstHdaCaptureRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable);
VOID     CsSstHdaCaptureCleanup(_In_ PCSSST_DSP Dsp);
VOID     CsSstHdaCaptureLpib(_In_ PCSSST_DSP Dsp);

// --- SOF firmware DMA trace (mtrace) -----------------------------------------
// CsSstHdaTracePrepare sets up + runs the trace HDA input stream (SD1/tag3) over the
// trace buffer. CsSstSofTraceInit allocates the buffer and sends TRACE_DMA_PARAMS_EXT
// so the firmware streams its log into it. CsSstSofTracePublish dumps the buffer (and
// the trace SD LPIB) to the diag registry as REG_BINARY for offline .ldc decoding.
NTSTATUS CsSstHdaTracePrepare(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes);
NTSTATUS CsSstSofTraceInit(_In_ PCSSST_DSP Dsp);
VOID     CsSstSofTracePublish(_In_ PCSSST_DSP Dsp);
// Free the fw-trace DMA buffers (no-op if tracing was never enabled). Called by teardown.
VOID     CsSstSofTraceCleanup(_In_opt_ PCSSST_DSP Dsp);

// --- headset SSP0 clock stream (keeps the RT5682 MCLK running) ---------------
// CsSstHdaHeadsetPrepare sets up + runs the silent headset output HDA stream (SD iss+1,
// tag 2) over Mdl. CsSstDspHeadsetClockOn builds the whole thing (HDA stream + PCM_PARAMS
// on host comp 6 + SSP0 DAI_CONFIG(HW_PARAMS) + TRIG_START) and leaves it running.
NTSTATUS CsSstHdaHeadsetPrepare(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                                _In_ ULONG PeriodBytes, _In_ USHORT SdFormat);
VOID     CsSstHdaHeadsetRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable);
NTSTATUS CsSstDspHeadsetClockOn(_In_ PCSSST_DSP Dsp);
// One-shot headset test tone: plays a ~470 Hz square wave through the SSP0 headset pipe
// (comp 6) for DurationMs, turning on the SSP0 MCLK (so the RT5682 PLL locks), then STOPS
// and frees cleanly. Unlike CsSstDspHeadsetClockOn this does NOT leave a persistent stream
// running, so it does not reproduce the S5 shutdown hang. For CML headset bring-up.
NTSTATUS CsSstDspHeadsetTone(_In_ PCSSST_DSP Dsp, _In_ ULONG DurationMs);
// Headset-mic capture test: captures from the RT5682 ADC on SSP0.IN and reports the loudest
// raw sample (HsMicRms). Non-zero = SSP0<->codec I2S link + clock work; zero = link/clock dead.
NTSTATUS CsSstDspHeadsetMicTest(_In_ PCSSST_DSP Dsp, _In_ ULONG DurationMs);
// Full-duplex DAC->ADC loopback test (play SSP0.OUT + capture SSP0.IN): proves whether the
// SSP0<->codec I2S DATA link is physically alive. Publishes HsLoop. See the .cpp for detail.
NTSTATUS CsSstDspHeadsetLoopback(_In_ PCSSST_DSP Dsp, _In_ ULONG DurationMs);

// --- high-level DSP playback stream (driven by the WaveRT miniport) ----------
// Build an HDA host stream over the WaveRT buffer, bind it to the host copier
// (PCM_PARAMS), and start the pipeline. Rate/Channels/ContainerBytes describe the
// host stream format. PASSIVE_LEVEL. Requires Dsp->PlaybackReady.
NTSTATUS CsSstDspStreamStart(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                             _In_ ULONG PeriodBytes, _In_ ULONG Rate, _In_ ULONG Channels,
                             _In_ ULONG Bits, _In_ BOOLEAN ToHeadset);
VOID     CsSstDspStreamStop(_In_ PCSSST_DSP Dsp);

// --- high-level DSP capture stream (DMIC, driven by the WaveRT mic miniport) ---
// Build an HDA input stream over the WaveRT capture buffer, bind it to the DMIC host
// copier (capture PCM_PARAMS), start the DMIC DAI + pipeline. Rate/Channels/Bits
// describe the host capture format (48k / 4ch / 32-bit for this board). PASSIVE_LEVEL.
// HeadsetMic=TRUE routes capture to the RT5682 mic on SSP0 (comp 16, 2ch, SSP0 clocked)
// instead of the DMIC array (comp 12, 4ch). PASSIVE_LEVEL.
NTSTATUS CsSstDspCaptureStart(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                              _In_ ULONG PeriodBytes, _In_ ULONG Rate, _In_ ULONG Channels,
                              _In_ ULONG Bits, _In_ BOOLEAN HeadsetMic);
VOID     CsSstDspCaptureStop(_In_ PCSSST_DSP Dsp);
// Mix the DSP's 4ch private capture buffer down to the WaveRT 2ch buffer, up to the
// current input-DMA position (LPIB). Called from the stream timer DPC (DISPATCH_LEVEL).
// Returns the number of 2ch bytes now valid in Dst (the capture play position).
_IRQL_requires_max_(DISPATCH_LEVEL)
ULONG    CsSstDspCaptureReduce(_In_ PCSSST_DSP Dsp, _Out_writes_bytes_(DstBytes) PVOID Dst,
                               _In_ ULONG DstBytes);

// Current output-DMA position (bytes read from the WaveRT buffer) of the active playback
// stream, or 0 if none. Reliable for playback (the host output stream LPIB reflects buffer
// consumption); GetPosition reports it instead of a free-running time estimate.
ULONG    CsSstDspPlaybackLpib(_In_ PCSSST_DSP Dsp);

// comp_id of the speaker (SSP1) volume/PGA component in the replayed topology
// (speaker pipeline base 0: host=0, volume=1, buf=2, buf=3, dai=4, sched=5).
#define CSSST_SPEAKER_VOL_COMPID 1
// The speaker playback pipeline is the FIRST 12 messages of the replay blob
// (pipe_new + 5 comp_new + 4 connect + complete + dai_config). PlaybackReady only
// needs those to have replayed OK, so a later pipeline's failure (headset/DMIC) can
// never disable the working speaker. CsSstSofReplay stops at the first failure, so
// ReplayOk >= this count means the speaker pipeline built successfully.
#define CSSST_SPEAKER_REPLAY_MSGS 12
// comp_id of the DMIC0 capture host (PCM1C) in the replayed topology (DMIC pipeline
// base 12: host=12, buffer=13, dai=14, sched=15).
#define CSSST_DMIC_HOST_COMPID 12
// comp_id of the HEADSET (SSP0) playback host (PCM0P) in the replayed topology
// (headset pipeline base 6: host=6, volume=7, ...).
#define CSSST_HEADSET_HOST_COMPID 6
#define CSSST_HEADSET_VOL_COMPID  7   // the SOF volume comp in the SSP0 headset pipeline
// comp_id of the HEADSET MIC (SSP0.IN capture) host in the replayed topology - it differs per
// platform, so pick it with CsSstHeadsetMicCompId(Dsp):
// - CML (tools/tplg_gen.py emit_ssp_capture_pipeline base 20): host=20 (16 is DMIC1 there).
// - TGL (tools/tplg_gen_tgl.py emit_headset_mic_ssp0 base 16): host=16. A single shared 20
//   (f8c5355, CML) made every TGL headset-mic PCM_PARAMS fail -ENODEV (-19): silent mic.
#define CSSST_HEADSET_MIC_COMPID_CML  20
#define CSSST_HEADSET_MIC_COMPID_TGL  16
// comp_ids of the HDMI/DP playback pipeline (CML tools/tplg_gen.py emit_hda_pipeline base 26:
// host=26, volume=27, buf=28, buf=29, HDA link dai=30, sched=31) and its HDA DAI index (iDisp1).
#define CSSST_HDMI_HOST_COMPID 26
#define CSSST_HDMI_VOL_COMPID  27
#define CSSST_HDMI_DAI_INDEX   0
// Set the speaker PGA gain from the Windows volume node. KsDbPerCh[] is in KS units
// (1/65536 dB); Muted forces gain 0. Converts dB->linear Q.16, stores the result in
// Dsp->SpeakerGainQ16, and sends COMP_SET_VALUE (no-op if the DSP isn't ready).
// PASSIVE_LEVEL (called from the topology property handler).
NTSTATUS CsSstDspSetSpeakerVolume(_In_ PCSSST_DSP Dsp, _In_reads_(NumCh) const LONG* KsDbPerCh,
                                  _In_ ULONG NumCh, _In_ BOOLEAN Muted);
// Re-apply Dsp->SpeakerGainQ16 to the PGA (used at bring-up and stream start).
VOID     CsSstDspApplySpeakerVolume(_In_ PCSSST_DSP Dsp);

// Headset (Headphones endpoint) volume - same as the speaker pair but drives the SSP0
// headset pipeline's volume comp (CSSST_HEADSET_VOL_COMPID) and Dsp->HeadsetGainQ16.
NTSTATUS CsSstDspSetHeadsetVolume(_In_ PCSSST_DSP Dsp, _In_reads_(NumCh) const LONG* KsDbPerCh,
                                  _In_ ULONG NumCh, _In_ BOOLEAN Muted);
VOID     CsSstDspApplyHeadsetVolume(_In_ PCSSST_DSP Dsp);

// Set a mic endpoint's capture gain from its Windows volume/mute nodes (HeadsetMic selects
// the headset Microphone vs the Microphone Array). KsDb is in KS units (1/65536 dB); it
// scales the reference gain (Dsp->CapGainRef: DmicCaptureGain / HeadsetMicGain) into
// Dsp->CapGainQ16, which CsSstDspCaptureReduce applies live - if that endpoint is the one
// capturing; otherwise it is stored and loaded when its capture starts. Muted -> the reduce
// emits silence. PASSIVE_LEVEL.
VOID     CsSstDspSetCaptureVolume(_In_ PCSSST_DSP Dsp, _In_ LONG KsDb, _In_ BOOLEAN Muted,
                                  _In_ BOOLEAN HeadsetMic);

// Ensure the DSP is powered + running; if it was powered down (MMIO reads
// 0xFFFFFFFF, e.g. after a cold-boot D3 transition) and the PCI function is still
// reachable, re-run the bring-up. No-op if already alive. PASSIVE_LEVEL. Called at
// stream start (lazy) and from the adapter power-management D0 handler (proactive).
NTSTATUS CsSstDspEnsureReady(_In_ PCSSST_DSP Dsp);

// Prepare the DSP for system sleep (D3): stop any active stream and put the DSP cores
// into reset / power the ADSP down, so the platform can enter S3 and the firmware can
// resume cleanly. Leaving the ADSP running across S3 hangs the (coreboot) firmware resume
// - the system wakes to a black screen needing a hard power cycle. The DSP is re-booted on
// the next D0 entry by CsSstDspEnsureReady. PASSIVE_LEVEL. Called from the adapter
// power-management D3 handler.
NTSTATUS CsSstDspSuspend(_In_ PCSSST_DSP Dsp);
// After CsSstDspSuspend on an S0 (Modern Standby idle) D3: shut the HDA controller side down.
_IRQL_requires_max_(PASSIVE_LEVEL)
VOID CsSstDspIdleQuiesceController(_In_ PCSSST_DSP Dsp);

// Snapshot the code-load stream's DMA position (SD_LPIB) and control/status into
// Dsp->DiagSdLpib / DiagSdCtlSts for bring-up diagnostics.
VOID     CsSstHdaCaptureDiag(_In_ PCSSST_DSP Dsp);

// --- HD-Audio link + display-audio codec (dsp/hda_codec.cpp) ----------------
// Dsp->HdmiLock (a KMUTEX: IRQL stays PASSIVE, so the registry diag writes inside are legal).
__forceinline VOID CsSstHdmiLock(_In_ PCSSST_DSP Dsp)
{
    (VOID)KeWaitForSingleObject(&Dsp->HdmiLock, Executive, KernelMode, FALSE, NULL);
}
__forceinline VOID CsSstHdmiUnlock(_In_ PCSSST_DSP Dsp) { (VOID)KeReleaseMutex(&Dsp->HdmiLock, FALSE); }
// Send one codec verb over the immediate command interface; *Response = the codec's reply.
NTSTATUS CsSstHdaCodecVerb(_In_ PCSSST_DSP Dsp, _In_ ULONG Verb, _Out_ ULONG* Response);
// Power up HD-Audio link 0 and return the codec presence mask (STATESTS). PASSIVE_LEVEL.
NTSTATUS CsSstHdaLinkPowerUp(_In_ PCSSST_DSP Dsp, _Out_ ULONG* CodecMask);
// Power up link 0, find the display-audio codec, enable all its pins/converters, power it
// to D0 and enumerate the widgets (Dsp->Hdmi*). Publishes "HdmiLink"/"HdmiCodec". PASSIVE_LEVEL.
NTSTATUS CsSstHdmiCodecInit(_In_ PCSSST_DSP Dsp);
// Scan every pin/device entry for a present sink (DP1.2 device list, or pin sense for single-
// device pins) and read its ELD; fills Dsp->HdmiConnected / HdmiActivePin / HdmiActiveDev / ELD
// fields. Returns TRUE if a sink is connected. Caller holds HdmiLock.
BOOLEAN  CsSstHdmiSense(_In_ PCSSST_DSP Dsp);
// Cheap presence poll (device lists / pin sense only); re-runs CsSstHdmiSense and returns TRUE
// when anything changed since the last scan. Caller holds HdmiLock. PASSIVE_LEVEL.
BOOLEAN  CsSstHdmiPoll(_In_ PCSSST_DSP Dsp);
// The display named by the last-read ELD as its Windows PnP id ("GSM0001" = DISPLAY\GSM0001):
// EDID manufacturer letters + product code. FALSE without an ELD. Caller holds HdmiLock.
BOOLEAN  CsSstHdmiEldDisplayId(_In_ PCSSST_DSP Dsp, _Out_writes_(8) PWCHAR Id);
// Route the first converter to the connected pin/device and start it on StreamTag with
// HdaFormat (2ch PCM): power, connection, amp, channel map, audio infoframe, stream id/format.
NTSTATUS CsSstHdmiCodecStreamSetup(_In_ PCSSST_DSP Dsp, _In_ ULONG StreamTag, _In_ USHORT HdaFormat);
// Detach the converter from the stream (stream id 0).
VOID     CsSstHdmiCodecStreamCleanup(_In_ PCSSST_DSP Dsp);
// Diagnostic: publish the display codec's pin/device/converter state as "HdmiDump".
VOID     CsSstHdmiCodecDump(_In_ PCSSST_DSP Dsp);

// --- HDMI host stream + link DMA (dsp/hda_stream.cpp) -------------------------
// Program the HDMI host output SD (index iss+2, tag 3) over Mdl like the headset stream.
NTSTATUS CsSstHdaHdmiPrepare(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                             _In_ ULONG PeriodBytes, _In_ USHORT SdFormat);
VOID     CsSstHdaHdmiRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable);
VOID     CsSstHdaHdmiCleanup(_In_ PCSSST_DSP Dsp);
// Reset + program the same-index link DMA (stream tag + link format) and map the tag onto
// HD-Audio link 0 (LOSIDV); Release undoes the mapping. LinkRun starts/stops the link DMA.
VOID     CsSstHdaHdmiLinkSetup(_In_ PCSSST_DSP Dsp, _In_ USHORT LinkFormat);
VOID     CsSstHdaHdmiLinkRun(_In_ PCSSST_DSP Dsp, _In_ BOOLEAN Enable);
VOID     CsSstHdaHdmiLinkRelease(_In_ PCSSST_DSP Dsp);

// --- HDMI playback (dsp/hdmi.cpp) -------------------------------------------
// Start/stop HDMI playback of a 48 kHz stereo ring (Mdl, BufBytes) of Bits-bit samples (16 =
// S16_LE, 24 = S24_4LE, 32 = S32_LE). Start fails with STATUS_DEVICE_NOT_CONNECTED when no
// display sink is present. PASSIVE_LEVEL.
NTSTATUS CsSstDspHdmiStart(_In_ PCSSST_DSP Dsp, _In_ PMDL Mdl, _In_ ULONG BufBytes,
                           _In_ ULONG PeriodBytes, _In_ ULONG Bits);
VOID     CsSstDspHdmiStop(_In_ PCSSST_DSP Dsp);
// Host DMA position (LPIB) of the running HDMI stream; 0 when stopped. Any IRQL <= DISPATCH.
ULONG    CsSstDspHdmiLpib(_In_ PCSSST_DSP Dsp);
// HDMI master volume (KS dB per channel, 1/65536 dB) / mute: stored, and applied to the HDMI
// PGA when a stream is running. PASSIVE_LEVEL.
NTSTATUS CsSstDspSetHdmiVolume(_In_ PCSSST_DSP Dsp, _In_reads_(NumCh) const LONG* KsDbPerCh,
                               _In_ ULONG NumCh, _In_ BOOLEAN Muted);
// One-shot test: play a tone on HDMI for DurationMs; publishes "HdmiTone". PASSIVE_LEVEL.
NTSTATUS CsSstDspHdmiTone(_In_ PCSSST_DSP Dsp, _In_ ULONG DurationMs);

NTSTATUS CsSstDspCreate(
    _In_ PVOID Adapter,
    _In_ const CSSST_PLATFORM_DESC* Platform,
    _In_ PVOID BarBase,
    _In_ ULONG BarLength,
    _In_opt_ PVOID HdaBarBase,
    _In_ ULONG HdaBarLength,
    _Outptr_ PCSSST_DSP* OutDsp);

VOID CsSstDspDestroy(_In_opt_ PCSSST_DSP Dsp);

EXTERN_C_END

#endif // _CSSST_DSP_H_
