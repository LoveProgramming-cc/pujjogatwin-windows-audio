/*++
    adapter.h - adapter-level prototypes and the adapter context.
--*/

#ifndef _CSSST_ADAPTER_H_
#define _CSSST_ADAPTER_H_

#include "common.h"

EXTERN_C_START

// Per-adapter context. PortCls hands this back to us as the device extension.
typedef struct _CSSST_ADAPTER {
    PDEVICE_OBJECT   DeviceObject;
    PDEVICE_OBJECT   PhysicalDeviceObject;
    CSSST_PLATFORM   Platform;
    USHORT           DeviceId;        // PCI device id (9D70/9D71/5A98)

    // Mapped hardware resources (filled in during StartDevice).
    PVOID            HdaBar;          // PCI BAR0: HD-Audio controller registers
    ULONG            HdaBarLen;
    PVOID            DspBar;          // PCI BAR4: ADSP/DSP registers + SRAM windows
    ULONG            DspBarLen;

    // DSP core object (PCSSST_DSP from dsp/sst_dsp.h). Opaque here.
    PVOID            Dsp;

    // Headset jack auto-switch (TGL): a watcher thread polls HeadsetJack (published by
    // the tglrt5682ctl codec driver) and, on a plug/unplug change, fires the Headphones
    // topology's jack-change KSEVENT so Windows re-queries presence and auto-switches
    // the default output. All PASSIVE_LEVEL.
    PVOID            HpPortEvents;    // IPortEvents* of the Headphones topology port (ref'd)
    PVOID            McPortEvents;    // IPortEvents* of the headset-mic-jack topology port (ref'd)
    PVOID            HdmiPortEvents;  // IPortEvents* of the HDMI topology port (ref'd, CML)
    LONG             HdmiReannounce;  // set when Windows subscribes to the HDMI jack event
    LONG             HdmiRepeatTicks; // watcher ticks left in which the last announcement repeats
    ULONG            HdmiInitRetryTicks; // watcher ticks since the display codec init last failed
    NTSTATUS         HdmiInitStatus;     // last init status the watcher retry published (HdmiInit)
    PVOID            JackThread;      // PKTHREAD of the watcher (ObReferenced), NULL if none
    KEVENT           JackStop;        // signaled to ask the watcher to exit
    LONG             LastJackState;   // last HeadsetJack the watcher saw (-1 = unknown)
} CSSST_ADAPTER, *PCSSST_ADAPTER;

// The started adapter (single-instance audio device), for miniports that need to
// reach the DSP for playback. NULL before StartDevice / after teardown.
PCSSST_ADAPTER CsSstGetAdapter(VOID);

// Publish the latest WaveRT-driven DSP stream-start result to the diagnostics key
// (so it can be read back over SSH after a WASAPI stream starts).
VOID CsSstPublishStreamResult(_In_ ULONG Active, _In_ LONG PcmError, _In_ LONG TrigError,
                              _In_ LONG DaiError, _In_ ULONG HostPosn, _In_ ULONG DaiPosn);

// Record the SetState(RUN) decision-gate variables (why the DSP stream did/didn't
// start) to the diagnostics key.
VOID CsSstPublishStreamGate(_In_ ULONG State, _In_ ULONG DspStream, _In_ ULONG Capture,
                            _In_ ULONG HasMdl, _In_ ULONG BufSize, _In_ ULONG Ready,
                            _In_ ULONG StreamActive);

// Dump an array of dwords to the diagnostics key as <Prefix>00..<Prefix>NN
// (diagnostic memory peek).
VOID CsSstPublishMemDump(_In_ PCWSTR Prefix, _In_reads_(Count) const ULONG* Data,
                         _In_ ULONG Count);

// Write a REG_BINARY value to the diagnostics key (e.g. a firmware trace dump).
VOID CsSstPublishBinary(_In_ PCWSTR Name, _In_reads_bytes_(Len) const VOID* Data, _In_ ULONG Len);

// Read a runtime-tunable DWORD flag from the diagnostics key (Default if absent).
ULONG CsSstDiagReadDword(_In_ PCWSTR Name, _In_ ULONG Default);

// Power-transition log (adapterpower.cpp): count driver entry points between device power
// transitions, to see what Windows asks for when it brings the device back to D0. Any IRQL.
enum {
    CSSST_PWRNOTE_JACK = 0, CSSST_PWRNOTE_VOLUME, CSSST_PWRNOTE_MUTE, CSSST_PWRNOTE_GEOMETRY,
    CSSST_PWRNOTE_NEWSTREAM, CSSST_PWRNOTE_SETSTATE, CSSST_PWRNOTE_COUNT
};
VOID CsSstPwrNote(_In_ ULONG Kind);
// Stream / DSP events interleaved into the same log (PASSIVE_LEVEL). A, B are event data.
enum {
    CSSST_PWREV_RENDER_START = 1, CSSST_PWREV_RENDER_STOP, CSSST_PWREV_CAPTURE_START,
    CSSST_PWREV_CAPTURE_STOP, CSSST_PWREV_DSP_REINIT, CSSST_PWREV_CTRL_QUIESCED = 7,
    CSSST_PWREV_REINIT_DEFERRED, CSSST_PWREV_CAPTURE_SKIPPED, CSSST_PWREV_CAPTURE_HANDOVER,
    CSSST_PWREV_CAPTURE_PREEMPT
};
VOID CsSstPwrEvent(_In_ ULONG Type, _In_ ULONG A, _In_ ULONG B);

// Drive the MAX98357A speaker amp SD_MODE GPIO (TRUE=on/high, FALSE=off/low). Used
// for per-stream amp power (stream start -> on, stop -> off). PASSIVE_LEVEL.
VOID CsSstAmpSetGpio(_In_ BOOLEAN On);

// PortCls callbacks.
DRIVER_ADD_DEVICE CsSstAddDevice;

NTSTATUS
CsSstStartDevice(
    _In_  PDEVICE_OBJECT      DeviceObject,
    _In_  PIRP                Irp,
    _In_  PRESOURCELIST       ResourceList
);

EXTERN_C_END

#endif // _CSSST_ADAPTER_H_
