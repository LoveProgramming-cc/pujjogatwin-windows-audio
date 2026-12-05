/*++
    driver.cpp - DriverEntry, AddDevice, StartDevice, subdevice install.

    PortCls adapter for the Intel cAVS audio DSP. StartDevice brings up the DSP
    and installs a Wave (WaveRT) + Topology subdevice pair per audio endpoint.
    Written against the documented PortCls API.
--*/

#include "common.h"
#include "adapter.h"
#include "endpoints.h"
#include "minwavert.h"
#include "mintopo.h"
#include "adapterpower.h"
#include "dsp/sst_dsp.h"
#include "dsp/sst_ipc.h"
#include <wdmguid.h>
#include <ksmedia.h>   // KSEVENTSETID_PinCapsChange / KSEVENT_PINCAPS_JACKINFOCHANGE

EXTERN_C_START
DRIVER_INITIALIZE DriverEntry;
EXTERN_C_END

// Single started adapter, published for miniports that drive the DSP (playback).
static PCSSST_ADAPTER g_CsSstAdapter = NULL;

PCSSST_ADAPTER CsSstGetAdapter(VOID)
{
    return g_CsSstAdapter;
}

// Forward decls of the registry diag helpers (defined below).
static NTSTATUS CsSstOpenDiagKey(_Out_ PHANDLE Key);
static VOID CsSstRegWriteDword(_In_ HANDLE Key, _In_ PCWSTR Name, _In_ ULONG Value);
static ULONG CsSstRegReadDword(_In_ HANDLE Key, _In_ PCWSTR Name, _In_ ULONG Default);

VOID CsSstPublishStreamGate(_In_ ULONG State, _In_ ULONG DspStream, _In_ ULONG Capture,
                            _In_ ULONG HasMdl, _In_ ULONG BufSize, _In_ ULONG Ready,
                            _In_ ULONG StreamActive)
{
    HANDLE key = NULL;
    if (NT_SUCCESS(CsSstOpenDiagKey(&key)) && key) {
        CsSstRegWriteDword(key, L"RtGateState", State);        // KSSTATE
        CsSstRegWriteDword(key, L"RtGateDspStream", DspStream); // m_bDspStream
        CsSstRegWriteDword(key, L"RtGateCapture", Capture);    // m_bCapture
        CsSstRegWriteDword(key, L"RtGateHasMdl", HasMdl);      // m_pMdl != NULL
        CsSstRegWriteDword(key, L"RtGateBufSize", BufSize);    // m_ulBufferSize
        CsSstRegWriteDword(key, L"RtGateReady", Ready);        // dsp->PlaybackReady
        CsSstRegWriteDword(key, L"RtGateActive", StreamActive);// dsp->StreamActive
        ZwClose(key);
    }
}

VOID CsSstPublishMemDump(_In_ PCWSTR Prefix, _In_reads_(Count) const ULONG* Data,
                         _In_ ULONG Count)
{
    HANDLE key = NULL;
    if (NT_SUCCESS(CsSstOpenDiagKey(&key)) && key) {
        WCHAR name[32];
        // prefix length (bounded)
        ULONG pl = 0;
        while (Prefix[pl] && pl < 24) { name[pl] = Prefix[pl]; pl++; }
        for (ULONG i = 0; i < Count && i < 100; i++) {
            name[pl + 0] = (WCHAR)(L'0' + (i / 10));
            name[pl + 1] = (WCHAR)(L'0' + (i % 10));
            name[pl + 2] = L'\0';
            CsSstRegWriteDword(key, name, Data[i]);
        }
        ZwClose(key);
    }
}

VOID CsSstPublishBinary(_In_ PCWSTR Name, _In_reads_bytes_(Len) const VOID* Data, _In_ ULONG Len)
{
    HANDLE key = NULL;
    if (NT_SUCCESS(CsSstOpenDiagKey(&key)) && key) {
        UNICODE_STRING v;
        RtlInitUnicodeString(&v, Name);
        (VOID)ZwSetValueKey(key, &v, 0, REG_BINARY, (PVOID)Data, Len);
        ZwClose(key);
    }
}

// Read a DWORD from the diagnostics key (HKLM\SOFTWARE\cmlrt5682), returning Default if
// absent. Used for runtime-tunable flags (e.g. TraceEnable).
ULONG CsSstDiagReadDword(_In_ PCWSTR Name, _In_ ULONG Default)
{
    HANDLE key = NULL;
    ULONG v = Default;
    if (NT_SUCCESS(CsSstOpenDiagKey(&key)) && key) {
        v = CsSstRegReadDword(key, Name, Default);
        ZwClose(key);
    }
    return v;
}

// Cross-driver signal to the tglrt5682ctl codec driver (which owns the RT5682 over I2C):
// bump HKLM\SOFTWARE\tglrt5682ctl\MicApply so its jack work item re-asserts the headset-mic
// ADCDAT-output enable (0x0070 bit15 clear) at capture start. Called at headset-mic
// capture start - belt-and-suspenders; g_Rt5682MicOn already sets it at codec init.
extern "C" VOID CsSstPublishMicApply(_In_ ULONG Counter)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, CSSST_CTL_KEY_W);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    HANDLE key = NULL;
    if (NT_SUCCESS(ZwCreateKey(&key, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL)) && key) {
        UNICODE_STRING v;
        RtlInitUnicodeString(&v, L"MicApply");
        ZwSetValueKey(key, &v, 0, REG_DWORD, &Counter, sizeof(Counter));
        ZwClose(key);
    }
}

// Cross-driver signal to the cmlrt5682 stub codec driver (which owns the RT5682 over I2C/SPB):
// set HKLM\SOFTWARE\cmlrt5682ctl\MclkLive = State. The DSP sets 1 right after it turns on the
// SSP0 MCLK (ssp_start) and 0 after the stream stops. The stub's PLL-apply poll flips the
// codec's GLB_CLK to SCLK<-PLL1 (0x2000) on the 0->1 edge, so PLL1 locks on the live 24 MHz
// MCLK (the write only lands while a clock is present - at boot with no MCLK it starves the
// core: the "dark headset" root cause). See memory cml-headset-clock-timing.
extern "C" VOID CsSstPublishMclkLive(_In_ ULONG State)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, CSSST_CTL_KEY_W);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    HANDLE key = NULL;
    if (NT_SUCCESS(ZwCreateKey(&key, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL)) && key) {
        UNICODE_STRING v;
        RtlInitUnicodeString(&v, L"MclkLive");
        ZwSetValueKey(key, &v, 0, REG_DWORD, &State, sizeof(State));
        ZwClose(key);
    }
}

// Read a DWORD from the stub's cmlrt5682ctl hive (e.g. PollApplies, which the stub increments once it
// has applied the codec clock/power-up). Lets the DSP BLOCK until the codec is ready in lockstep
// mode (CmlLockstep) instead of guessing with a fixed CmlPllSettleMs sleep. PASSIVE_LEVEL.
extern "C" ULONG CsSstReadCtlKey(_In_ PCWSTR Name, _In_ ULONG Default)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, CSSST_CTL_KEY_W);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    HANDLE key = NULL;
    ULONG val = Default;
    if (NT_SUCCESS(ZwOpenKey(&key, KEY_READ, &oa)) && key) {
        val = CsSstRegReadDword(key, Name, Default);
        ZwClose(key);
    }
    return val;
}

// Write a DWORD into the stub's cmlrt5682ctl hive (LockGo / LockDone for the lockstep handshake).
extern "C" VOID CsSstWriteCtlKey(_In_ PCWSTR Name, _In_ ULONG Value)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, CSSST_CTL_KEY_W);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    HANDLE key = NULL;
    if (NT_SUCCESS(ZwCreateKey(&key, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL)) && key) {
        UNICODE_STRING v;
        RtlInitUnicodeString(&v, Name);
        ZwSetValueKey(key, &v, 0, REG_DWORD, &Value, sizeof(Value));
        ZwClose(key);
    }
}

VOID CsSstPublishStreamResult(_In_ ULONG Active, _In_ LONG PcmError, _In_ LONG TrigError,
                              _In_ LONG DaiError, _In_ ULONG HostPosn, _In_ ULONG DaiPosn)
{
    HANDLE key = NULL;
    if (NT_SUCCESS(CsSstOpenDiagKey(&key)) && key) {
        CsSstRegWriteDword(key, L"RtStreamActive", Active);
        CsSstRegWriteDword(key, L"RtStreamPcmError", (ULONG)PcmError);
        CsSstRegWriteDword(key, L"RtStreamTrigError", (ULONG)TrigError);
        CsSstRegWriteDword(key, L"RtStreamDaiError", (ULONG)DaiError);
        CsSstRegWriteDword(key, L"RtStreamHostPosn", HostPosn);
        CsSstRegWriteDword(key, L"RtStreamDaiPosn", DaiPosn);
        // Richer position diagnostics (second sample + liveness) read straight
        // from the DSP context, to diagnose why dai_posn stays 0.
        if (g_CsSstAdapter && g_CsSstAdapter->Dsp) {
            PCSSST_DSP dsp = (PCSSST_DSP)g_CsSstAdapter->Dsp;
            CsSstRegWriteDword(key, L"RtStreamHostPosn2", dsp->DiagHostPosn2);
            CsSstRegWriteDword(key, L"RtStreamDaiPosn2",  dsp->DiagDaiPosn2);
            CsSstRegWriteDword(key, L"RtStreamCompPosn",  dsp->DiagCompPosn);
            CsSstRegWriteDword(key, L"RtStreamWallHz",    dsp->DiagPosnWallHz);
            CsSstRegWriteDword(key, L"RtStreamWall0",     dsp->DiagPosnWall0);
            CsSstRegWriteDword(key, L"RtStreamWall1",     dsp->DiagPosnWall1);
            CsSstRegWriteDword(key, L"RtStreamPosnOffset", dsp->SofPosnOffset);
            CsSstRegWriteDword(key, L"RtStreamRate",       dsp->DiagStreamRate);
            CsSstRegWriteDword(key, L"RtStreamChBits",     dsp->DiagStreamChBits);
            CsSstRegWriteDword(key, L"RtStreamFrameFmt",   dsp->DiagStreamFrameFmt);
            CsSstRegWriteDword(key, L"RtStreamLpib0",      dsp->DiagStreamLpib0);
            CsSstRegWriteDword(key, L"RtStreamLpibDelta",  dsp->DiagLpibDelta);
            CsSstRegWriteDword(key, L"RtStreamLpib",       dsp->DiagStreamLpib);
            CsSstRegWriteDword(key, L"RtStreamSdCtl",      dsp->DiagStreamCtl);
            CsSstRegWriteDword(key, L"RtStreamHostPosn3",  dsp->DiagHostPosn3);
            CsSstRegWriteDword(key, L"RtStreamDaiPosn3",   dsp->DiagDaiPosn3);
            CsSstRegWriteDword(key, L"RtStreamNotifyCnt",  dsp->DiagNotifyCount);
            CsSstRegWriteDword(key, L"RtStreamFwPanic",    dsp->DiagFwPanic);
            CsSstRegWriteDword(key, L"RtStreamIpcPrimary", dsp->DiagIpcPrimary);
            CsSstRegWriteDword(key, L"RtStreamIpcExt",     dsp->DiagIpcExt);
        }
        ZwClose(key);
    }
}

// NB: kernel C++ operator new/delete (incl. the (POOL_TYPE, tag) placement form
// and placement delete) are provided inline by <stdunk.h> in this WDK, so we do
// not define our own.

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, CsSstAddDevice)
#pragma alloc_text(PAGE, CsSstStartDevice)
#endif

//============================================================================
// Device teardown on PnP remove. PortCls owns the PnP dispatch, so we hook
// IRP_MJ_PNP and, on IRP_MN_REMOVE_DEVICE, undo what StartDevice set up (power
// down + destroy the DSP, unmap the BARs) before forwarding to PortCls. Without
// this the BAR mappings, the DSP object, its DMA buffers and the IPC interrupt
// leak on every disable/enable, uninstall and driver-update cycle.
//============================================================================
static PDRIVER_DISPATCH g_CsSstPnpNext = NULL;

//============================================================================
// Headset jack auto-switch watcher (TGL). A PASSIVE_LEVEL system thread polls
// HeadsetJack (published by the tglrt5682ctl codec driver at ~300ms) once a second and,
// when the plug state changes, fires the Headphones topology's JACKINFOCHANGE event
// so the Windows audio engine re-queries jack presence and auto-switches the default
// render device. Exits when JackStop is signaled (CsSstTeardown).
//============================================================================
extern "C" ULONG CsSstEffectiveJack(void);   // override-aware plug state (mintopo.cpp)
static LONG g_JackFireCount = 0;

// One jack poll: on a plug-state change, fire JACKINFOCHANGE on both jack endpoints.
// Shared by the TGL jack watcher and the CML tone watcher. PASSIVE_LEVEL.
static VOID
CsSstJackPoll(_In_ PCSSST_ADAPTER adapter)
{
    LONG jack = (LONG)CsSstEffectiveJack();   // override-aware (JackOverride for testing)
    if (jack != adapter->LastJackState) {
        adapter->LastJackState = jack;
        // Fire JACKINFOCHANGE on BOTH jack endpoints - the Headphones render port (phys
        // pin KSPIN_TOPO_R_PHYS) and the headset-mic capture port (phys pin
        // KSPIN_TOPO_C_PHYS) - so Windows re-queries presence and shows/hides each.
        PPORTEVENTS hp = (PPORTEVENTS)adapter->HpPortEvents;
        PPORTEVENTS mc = (PPORTEVENTS)adapter->McPortEvents;
        if (hp) {
            hp->GenerateEventList((GUID*)&KSEVENTSETID_PinCapsChange,
                                  KSEVENT_PINCAPS_JACKINFOCHANGE,
                                  TRUE, KSPIN_TOPO_R_PHYS, FALSE, 0);
        }
        if (mc) {
            mc->GenerateEventList((GUID*)&KSEVENTSETID_PinCapsChange,
                                  KSEVENT_PINCAPS_JACKINFOCHANGE,
                                  TRUE, KSPIN_TOPO_C_PHYS, FALSE, 0);
        }
        // DIAGNOSTIC: record that the watcher saw a change and fired (which ports).
        ULONG info[3] = { (ULONG)InterlockedIncrement(&g_JackFireCount), (ULONG)jack,
                          (hp ? 1u : 0u) | (mc ? 2u : 0u) };
        CsSstPublishMemDump(L"JackFire", info, 3);
    }
}

// Is the display with PnP id Id (e.g. "GSM0001") attached? Windows enables a monitor's
// GUID_DEVINTERFACE_MONITOR interface (\??\DISPLAY#GSM0001#...) only while the display is
// connected. If the interface list cannot be read, trust the codec (TRUE). PASSIVE_LEVEL.
static const GUID CsSstGuidMonitorInterface =
    { 0xe6f07b5f, 0xee97, 0x4a90, { 0xb0, 0x76, 0x33, 0xf5, 0x7b, 0xf4, 0xea, 0xa7 } };
static BOOLEAN
CsSstDisplayAttached(_In_ PCWSTR Id)
{
    PWSTR list = NULL;
    if (!NT_SUCCESS(IoGetDeviceInterfaces(&CsSstGuidMonitorInterface, NULL, 0, &list)) || !list) {
        return TRUE;
    }
    const SIZE_T n = wcslen(Id);
    BOOLEAN found = FALSE;
    for (PWSTR p = list; *p && !found; p += wcslen(p) + 1) {
        for (PWSTR d = p; *d; d++) {
            if (_wcsnicmp(d, L"DISPLAY#", 8) == 0) {
                found = (_wcsnicmp(d + 8, Id, n) == 0 && d[8 + n] == L'#');
                break;
            }
        }
    }
    ExFreePool(list);
    return found;
}

// One HDMI presence poll (CML, TGL): when the display codec reports a sink appearing, leaving or
// changing - or Windows attaching/detaching the display the codec names - fire JACKINFOCHANGE
// on the HDMI endpoint so Windows re-reads presence (activates / unplugs "Digital Output").
// PASSIVE_LEVEL.
static VOID
CsSstHdmiWatch(_In_ PCSSST_ADAPTER adapter)
{
    PCSSST_DSP dsp = (PCSSST_DSP)adapter->Dsp;
    // Only while the DSP/controller is up: suspended (D3) or awaiting re-init, the link and the
    // codec are powered down - no verbs, and the last known presence stands until the re-init.
    if (!dsp || !dsp->PlaybackReady) { return; }
    // At boot the display codec can be on the link (STATESTS) but not answer verbs yet, so the
    // bring-up's init fails; retry it every 2 s rather than leaving HDMI dead until a reinstall.
    if (!dsp->HdmiCodecReady) {
        if (++adapter->HdmiInitRetryTicks % 4 != 0) { return; }
        CsSstHdmiLock(dsp);
        const NTSTATUS hs = CsSstHdmiCodecInit(dsp);
        if (NT_SUCCESS(hs)) {
            (VOID)CsSstHdmiSense(dsp);
            dsp->HdmiPresenceSig = MAXULONG64;   // announce the (re)initialized state
        }
        CsSstHdmiUnlock(dsp);
        // HdmiInit shows the latest init status (bring-up or retry): a success (once per
        // recovery, the retries stop then) or a failure that differs from the last one.
        if (NT_SUCCESS(hs) || hs != adapter->HdmiInitStatus) {
            adapter->HdmiInitStatus = hs;
            ULONG hi = (ULONG)hs;
            CsSstPublishMemDump(L"HdmiInit", &hi, 1);
        }
        if (!dsp->HdmiCodecReady) { return; }
    }
    // The PnP query runs outside HdmiLock (no PnP calls with the codec mutex held).
    WCHAR id[8];
    CsSstHdmiLock(dsp);
    const BOOLEAN haveId = CsSstHdmiEldDisplayId(dsp, id);
    CsSstHdmiUnlock(dsp);
    const BOOLEAN attached = haveId ? CsSstDisplayAttached(id) : TRUE;
    CsSstHdmiLock(dsp);
    dsp->HdmiMonitorOk = attached;
    const BOOLEAN reannounce = (InterlockedExchange(&adapter->HdmiReannounce, 0) != 0);
    BOOLEAN changed = CsSstHdmiPoll(dsp) || reannounce;
    // Each announcement is repeated 2, 4 and 6 s later: at boot the audio service subscribes
    // while it is still building the endpoint and drops a change it gets then (the HDMI
    // endpoint stayed "not present" with a TV connected). It re-reads the jack per event.
    if (changed) {
        adapter->HdmiRepeatTicks = 12;
    } else if (adapter->HdmiRepeatTicks > 0) {
        changed = ((--adapter->HdmiRepeatTicks % 4) == 0);
    }
    const BOOLEAN connected = dsp->HdmiConnected;
    CsSstHdmiUnlock(dsp);
    PPORTEVENTS pe = (PPORTEVENTS)adapter->HdmiPortEvents;
    if (changed && pe) {
        pe->GenerateEventList((GUID*)&KSEVENTSETID_PinCapsChange, KSEVENT_PINCAPS_JACKINFOCHANGE,
                              TRUE, KSPIN_TOPO_R_PHYS, FALSE, 0);
    }
    if (changed) {
        static LONG fires = 0;
        ULONG info[4] = { (ULONG)InterlockedIncrement(&fires), connected ? 1u : 0u,
                          (ULONG)dsp->HdmiPresenceSig, (ULONG)(dsp->HdmiPresenceSig >> 32) };
        CsSstPublishMemDump(L"HdmiFire", info, 4);   // count, connected, presence signature lo, hi
    }
}

static KSTART_ROUTINE CsSstJackWatchThread;
static VOID
CsSstJackWatchThread(_In_ PVOID Context)
{
    PCSSST_ADAPTER adapter = (PCSSST_ADAPTER)Context;
    LARGE_INTEGER interval;
    interval.QuadPart = -5LL * 1000 * 1000;   // 500 ms poll (100ns units)
    const BOOLEAN jackWatch = (CsSstDiagReadDword(L"JackWatch", 1) != 0);
    const BOOLEAN hdmiWatch = (CsSstDiagReadDword(L"HdmiWatch", 1) != 0);
    for (;;) {
        NTSTATUS w = KeWaitForSingleObject(&adapter->JackStop, Executive, KernelMode, FALSE, &interval);
        if (w == STATUS_SUCCESS) { break; }    // JackStop signaled -> exit
        if (jackWatch) { CsSstJackPoll(adapter); }   // headset plug state (RT5682)
        if (hdmiWatch && adapter->Platform != CsSstPlatformAdln) { CsSstHdmiWatch(adapter); }  // display sink presence (display codec)
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

// CML headset bring-up: a runtime tone trigger. Polls HKLM\SOFTWARE\cmlrt5682\CmlToneNow
// (a counter); when it changes to a new non-zero value, plays a one-shot headset test tone
// (CsSstDspHeadsetTone) at CmlToneMs. Lets us fire the tone on demand (to coordinate with a
// remote mic recording) without a device reinstall. Reuses the jack watcher's thread/stop
// fields (the jack watcher is TGL-only, so they are free on CML). PASSIVE_LEVEL.
static KSTART_ROUTINE CsSstToneWatchThread;
static VOID
CsSstToneWatchThread(_In_ PVOID Context)
{
    PCSSST_ADAPTER adapter = (PCSSST_ADAPTER)Context;
    LARGE_INTEGER interval; interval.QuadPart = -5LL * 1000 * 1000;   // 500 ms poll
    // Seed from the persisted counters so stale values left from a previous session do not
    // auto-fire a test at boot (a boot-time tone would also hold the tag-2 channel).
    LONG lastTone = (LONG)CsSstDiagReadDword(L"CmlToneNow", 0);
    LONG lastMic  = (LONG)CsSstDiagReadDword(L"CmlMicNow", 0);
    LONG lastLoop = (LONG)CsSstDiagReadDword(L"CmlLoopNow", 0);
    LONG lastTd   = (LONG)CsSstDiagReadDword(L"CmlTraceDump", 0);
    LONG lastHs   = (LONG)CsSstDiagReadDword(L"HdmiSenseNow", 0);
    LONG lastHt   = (LONG)CsSstDiagReadDword(L"HdmiToneNow", 0);
    const BOOLEAN jackWatch = (CsSstDiagReadDword(L"JackWatch", 1) != 0);
    const BOOLEAN hdmiWatch = (CsSstDiagReadDword(L"HdmiWatch", 1) != 0);
    for (;;) {
        NTSTATUS w = KeWaitForSingleObject(&adapter->JackStop, Executive, KernelMode, FALSE, &interval);
        if (w == STATUS_SUCCESS) { break; }   // JackStop signaled -> exit
        if (jackWatch) { CsSstJackPoll(adapter); }   // CML headset plug state (stub-published)
        if (hdmiWatch && adapter->Platform != CsSstPlatformAdln) { CsSstHdmiWatch(adapter); }  // display sink presence (display codec)
        PCSSST_DSP dsp = (PCSSST_DSP)adapter->Dsp;
        LONG now = (LONG)CsSstDiagReadDword(L"CmlToneNow", 0);
        if (now != 0 && now != lastTone) {
            lastTone = now;
            if (dsp) {
                ULONG ms = CsSstDiagReadDword(L"CmlToneMs", 2000);
                if (ms > 60000) { ms = 60000; }   // raised from 10s for long analyzer tests
                (VOID)CsSstDspHeadsetTone(dsp, ms);
            }
        }
        // Headset-MIC capture test on demand: bump CmlMicNow to capture from SSP0.IN and
        // report the loudest raw sample (HsMicRms) - decisive link/clock diagnostic.
        LONG micNow = (LONG)CsSstDiagReadDword(L"CmlMicNow", 0);
        if (micNow != 0 && micNow != lastMic) {
            lastMic = micNow;
            if (dsp) {
                ULONG ms = CsSstDiagReadDword(L"CmlMicMs", 2000);
                if (ms > 10000) { ms = 10000; }
                (VOID)CsSstDspHeadsetMicTest(dsp, ms);
            }
        }
        // Full-duplex DAC->ADC loopback test on demand (bump CmlLoopNow): play + capture SSP0
        // together so a codec-internal loopback (stub LoopbackToo) proves the I2S data link.
        LONG loopNow = (LONG)CsSstDiagReadDword(L"CmlLoopNow", 0);
        if (loopNow != 0 && loopNow != lastLoop) {
            lastLoop = loopNow;
            if (dsp) {
                ULONG ms = CsSstDiagReadDword(L"CmlLoopMs", 2000);
                if (ms > 10000) { ms = 10000; }
                (VOID)CsSstDspHeadsetLoopback(dsp, ms);
            }
        }
        // On-demand fw-trace snapshot (bump CmlTraceDump): publish the SOF DMA-trace ring WITHOUT
        // running any stream here, so we can capture what the firmware did during an EXTERNAL
        // playback (e.g. a real SPEAKER tone on SSP1 via Windows) and compare the WORKING transmit
        // path to the silent SSP0 headset path. Needs TraceEnable=1 (ring set up at DSP boot).
        LONG tdNow = (LONG)CsSstDiagReadDword(L"CmlTraceDump", 0);
        if (tdNow != 0 && tdNow != lastTd) {
            lastTd = tdNow;
            if (dsp) { CsSstSofTracePublish(dsp); }
        }
        // HDMI presence re-scan on demand (bump HdmiSenseNow): pin sense + ELD of every
        // display-codec pin/device, published as HdmiPins/HdmiEld.
        LONG hsNow = (LONG)CsSstDiagReadDword(L"HdmiSenseNow", 0);
        if (hsNow != 0 && hsNow != lastHs) {
            lastHs = hsNow;
            if (dsp && dsp->HdmiCodecReady) {
                CsSstHdmiLock(dsp);
                (VOID)CsSstHdmiSense(dsp);
                CsSstHdmiCodecDump(dsp);
                CsSstHdmiUnlock(dsp);
            }
        }
        // HDMI test tone on demand (bump HdmiToneNow), HdmiToneMs long; result in HdmiTone.
        LONG htNow = (LONG)CsSstDiagReadDword(L"HdmiToneNow", 0);
        if (htNow != 0 && htNow != lastHt) {
            lastHt = htNow;
            if (dsp) {
                ULONG ms = CsSstDiagReadDword(L"HdmiToneMs", 5000);
                if (ms > 60000) { ms = 60000; }
                (VOID)CsSstDspHdmiTone(dsp, ms);
            }
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID
CsSstTeardown(_In_ PDEVICE_OBJECT DeviceObject)
{
    // Our context lives after PortCls's extension (same layout as StartDevice).
    PCSSST_ADAPTER adapter =
        (PCSSST_ADAPTER)((PUCHAR)DeviceObject->DeviceExtension + PORT_CLASS_DEVICE_EXTENSION_SIZE);

    // Stop the jack watcher thread first (before PortCls destroys the topology miniport
    // that owns HpPortEvents, which the thread touches).
    if (adapter->JackThread) {
        KeSetEvent(&adapter->JackStop, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(adapter->JackThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(adapter->JackThread);
        adapter->JackThread = NULL;
    }

    // Unpublish first, so a miniport reaching the DSP via CsSstGetAdapter() sees nothing.
    if (g_CsSstAdapter == adapter) { g_CsSstAdapter = NULL; }

    CsSstAmpSetGpio(FALSE);   // idle the speaker amp GPIO

    // Power down + destroy the DSP (stops streams, frees DMA buffers, disconnects the IPC
    // interrupt, powers the core down) WHILE its BARs are still mapped - PowerDown uses them.
    PCSSST_DSP dsp = (PCSSST_DSP)adapter->Dsp;
    adapter->Dsp = NULL;
    if (dsp) { CsSstDspDestroy(dsp); }

    // Now unmap the hardware BARs that StartDevice mapped.
    if (adapter->HdaBar) { MmUnmapIoSpace(adapter->HdaBar, adapter->HdaBarLen);
                           adapter->HdaBar = NULL; adapter->HdaBarLen = 0; }
    if (adapter->DspBar) { MmUnmapIoSpace(adapter->DspBar, adapter->DspBarLen);
                           adapter->DspBar = NULL; adapter->DspBarLen = 0; }

    // Diagnostic: bump a persisted teardown counter so a clean remove is observable over
    // SSH (no kernel debugger). Also records that the hook ran on this remove.
    {
        HANDLE key = NULL;
        if (NT_SUCCESS(CsSstOpenDiagKey(&key)) && key) {
            CsSstRegWriteDword(key, L"TeardownCount", CsSstDiagReadDword(L"TeardownCount", 0) + 1);
            ZwClose(key);
        }
    }
    DBGPRINT("device teardown complete (DSP destroyed, BARs unmapped)");
}

static NTSTATUS
CsSstPnpDispatch(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    if (sl->MajorFunction == IRP_MJ_PNP && sl->MinorFunction == IRP_MN_REMOVE_DEVICE) {
        CsSstTeardown(DeviceObject);   // before PortCls deletes the FDO
    }
    return g_CsSstPnpNext(DeviceObject, Irp);   // chain to PortCls
}

//============================================================================
// DriverEntry
//============================================================================
_Use_decl_annotations_
NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPathName)
{
    DBGPRINT("DriverEntry");

    NTSTATUS status = PcInitializeAdapterDriver(
        DriverObject, RegistryPathName, (PDRIVER_ADD_DEVICE)CsSstAddDevice);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("PcInitializeAdapterDriver failed 0x%08x", status);
        return status;
    }
    // Hook the (PortCls-installed) PnP dispatch so we tear down hardware on device remove.
    g_CsSstPnpNext = DriverObject->MajorFunction[IRP_MJ_PNP];
    DriverObject->MajorFunction[IRP_MJ_PNP] = CsSstPnpDispatch;
    return status;
}

//============================================================================
// AddDevice
//============================================================================
_Use_decl_annotations_
NTSTATUS
CsSstAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT PhysicalDeviceObject)
{
    PAGED_CODE();
    DBGPRINT("AddDevice");

    // Our context lives after PortCls's own extension; a nonzero size smaller than
    // PORT_CLASS_DEVICE_EXTENSION_SIZE is illegal (returns STATUS_INVALID_PARAMETER).
    NTSTATUS status = PcAddAdapterDevice(
        DriverObject, PhysicalDeviceObject,
        (PCPFNSTARTDEVICE)CsSstStartDevice, CSSST_MAX_MINIPORTS,
        PORT_CLASS_DEVICE_EXTENSION_SIZE + sizeof(CSSST_ADAPTER));
    if (!NT_SUCCESS(status)) {
        DBGPRINT("PcAddAdapterDevice failed 0x%08x", status);
    }
    return status;
}

//============================================================================
// InstallSubdevice - create a port of PortClassId, bind a miniport, register.
// On success returns an addref'd PPORT in *OutPort (caller releases).
//============================================================================
typedef NTSTATUS (*PFN_CREATE_MINIPORT)(PUNKNOWN*, PUNKNOWN, POOL_TYPE, PCSSST_ENDPOINT);

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS
InstallSubdevice(
    _In_  PDEVICE_OBJECT      DeviceObject,
    _In_  PIRP                Irp,
    _In_  PRESOURCELIST       ResourceList,
    _In_  REFGUID             PortClassId,
    _In_  PCWSTR              Name,
    _In_  PFN_CREATE_MINIPORT Create,
    _In_  PCSSST_ENDPOINT     Endpoint,
    _Outptr_ PPORT*           OutPort)
{
    PAGED_CODE();
    *OutPort = NULL;

    PPORT port = NULL;
    NTSTATUS status = PcNewPort(&port, PortClassId);
    if (!NT_SUCCESS(status)) {
        DBGPRINT("PcNewPort(%ws) failed 0x%08x", Name, status);
        return status;
    }

    PUNKNOWN miniport = NULL;
    status = Create(&miniport, NULL, NonPagedPoolNx, Endpoint);
    if (NT_SUCCESS(status)) {
        status = port->Init(DeviceObject, Irp, miniport, NULL, ResourceList);
        if (NT_SUCCESS(status)) {
            status = PcRegisterSubdevice(DeviceObject, (PWSTR)Name, port);
            if (!NT_SUCCESS(status)) {
                DBGPRINT("PcRegisterSubdevice(%ws) failed 0x%08x", Name, status);
            }
        } else {
            DBGPRINT("port->Init(%ws) failed 0x%08x", Name, status);
        }
        miniport->Release();
    }

    if (NT_SUCCESS(status)) {
        *OutPort = port;          // hand the reference to the caller
    } else {
        port->Release();
    }
    return status;
}

//============================================================================
// PCI device-id query (via BUS_INTERFACE_STANDARD) and MMIO BAR mapping.
//============================================================================
static IO_COMPLETION_ROUTINE CsSstSyncComplete;
_Use_decl_annotations_
static NTSTATUS
CsSstSyncComplete(PDEVICE_OBJECT, PIRP, PVOID Context)
{
    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS
CsSstGetPciDeviceId(_In_ PDEVICE_OBJECT Fdo, _Out_ USHORT* DeviceId)
{
    PAGED_CODE();
    *DeviceId = 0;

    BUS_INTERFACE_STANDARD bus;
    RtlZeroMemory(&bus, sizeof(bus));

    KEVENT ev;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);

    PDEVICE_OBJECT target = IoGetAttachedDeviceReference(Fdo);
    PIRP irp = IoAllocateIrp(target->StackSize, FALSE);
    if (!irp) {
        ObDereferenceObject(target);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
    sl->MajorFunction = IRP_MJ_PNP;
    sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sl->Parameters.QueryInterface.InterfaceType = &GUID_BUS_INTERFACE_STANDARD;
    sl->Parameters.QueryInterface.Size = sizeof(BUS_INTERFACE_STANDARD);
    sl->Parameters.QueryInterface.Version = 1;
    sl->Parameters.QueryInterface.Interface = (PINTERFACE)&bus;
    sl->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    IoSetCompletionRoutine(irp, CsSstSyncComplete, &ev, TRUE, TRUE, TRUE);

    NTSTATUS status = IoCallDriver(target, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
    }
    IoFreeIrp(irp);
    ObDereferenceObject(target);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PCI_COMMON_HEADER hdr;
    RtlZeroMemory(&hdr, sizeof(hdr));
    ULONG got = bus.GetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, &hdr, 0, sizeof(hdr));
    bus.InterfaceDereference(bus.Context);
    if (got < FIELD_OFFSET(PCI_COMMON_HEADER, DeviceID) + sizeof(USHORT)) {
        return STATUS_UNSUCCESSFUL;
    }
    *DeviceId = hdr.DeviceID;
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS
CsSstMapMemoryIndex(_In_ PRESOURCELIST ResourceList, _In_ ULONG Index,
    _Out_ PVOID* OutBase, _Out_ ULONG* OutLen)
{
    PAGED_CODE();
    *OutBase = NULL;
    *OutLen = 0;

    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem =
        ResourceList->FindTranslatedEntry(CmResourceTypeMemory, Index);
    if (!mem) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    PVOID base = MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length,
                                PAGE_READWRITE | PAGE_NOCACHE);
    if (!base) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *OutBase = base;
    *OutLen  = mem->u.Memory.Length;
    return STATUS_SUCCESS;
}

//============================================================================
// Bring-up diagnostics via registry (HKLM\SOFTWARE\cmlrt5682) - lets us read
// real-hardware results over SSH without a kernel debugger, and gate the risky
// DSP power-up behind a one-shot flag so a bugcheck can't cause a boot loop.
//============================================================================
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS CsSstOpenDiagKey(_Out_ PHANDLE Key)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"\\Registry\\Machine\\SOFTWARE\\" CSSST_DRIVER_NAME_W);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    return ZwCreateKey(Key, KEY_READ | KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
}

static VOID CsSstRegWriteDword(_In_ HANDLE Key, _In_ PCWSTR Name, _In_ ULONG Value)
{
    UNICODE_STRING v;
    RtlInitUnicodeString(&v, Name);
    ZwSetValueKey(Key, &v, 0, REG_DWORD, &Value, sizeof(Value));
}

static ULONG CsSstRegReadDword(_In_ HANDLE Key, _In_ PCWSTR Name, _In_ ULONG Default)
{
    UNICODE_STRING v;
    RtlInitUnicodeString(&v, Name);
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)] = {0};
    ULONG len = 0;
    NTSTATUS st = ZwQueryValueKey(Key, &v, KeyValuePartialInformation, buf, sizeof(buf), &len);
    if (NT_SUCCESS(st)) {
        PKEY_VALUE_PARTIAL_INFORMATION p = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (p->Type == REG_DWORD && p->DataLength >= sizeof(ULONG)) {
            return *(PULONG)p->Data;
        }
    }
    return Default;
}

// Drive the MAX98357A amplifier SD_MODE GPIO high so the speaker amp is enabled.
// The amp is ACPI\MX98357A (\_SB.PCI0.HDAS.MAXM); its _CRS GpioIo is pin 163 on
// \_SB.PCI0.GPIO (Intel INT34BB, CML-LP). ACPI uses the gpio_base numbering, so
// 163 = GPP_H_3 = pinctrl pin 120 = pad index 52 in community 1 (pins 68..180,
// MMIO base PID_GPIOCOM1 = P2SB(0xFD000000)+0x6D0000 = 0xFD6D0000). PADCFG0 =
// base + padbar(read from base+0x0C) + padIndex*16. Driving GPIO output high:
// PMODE=0 (GPIO), TXDIS=0 (enable output), RXDIS=1, TXSTATE=1. All of base/pad
// are registry-tunable (AmpGpioBase/AmpGpioPad) so we can correct over SSH, and
// before/after DW0 are logged to verify. Enabled by default; AmpGpioDisable=1 opts out.
// Drive the MAX98357A SD_MODE GPIO high (On=amp enabled) or low (On=FALSE, amp off,
// idle power saving). Per-stream: the DSP stream start/stop toggles it so the amp is
// only powered while audio is playing. AmpGpioDisable=1 is the escape hatch.
_IRQL_requires_max_(PASSIVE_LEVEL)
#ifdef CSSST_BUILD_PUJ
#include "../pujamp/interface.h"
extern "C" NTSTATUS PujAmpPower(BOOLEAN enable)
{
    PAGED_CODE();
    PWSTR links = NULL;
    NTSTATUS s = IoGetDeviceInterfaces(&PujAmpInterface, NULL, 0, &links);
    if (!NT_SUCCESS(s)) { return s; }
    PFILE_OBJECT file = NULL;
    PDEVICE_OBJECT device = NULL;
    if (!*links || links[wcslen(links) + 1]) {
        ExFreePool(links);
        return STATUS_DEVICE_NOT_READY;
    }
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, links);
    s = IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &file, &device);
    ExFreePool(links);
    if (!NT_SUCCESS(s)) { return s; }
    IO_STATUS_BLOCK io = {};
    KEVENT event;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    PIRP irp = IoBuildDeviceIoControlRequest(IOCTL_PUJ_AMP_POWER, device, &enable,
                                             sizeof(enable), NULL, 0, TRUE, &event, &io);
    if (!irp) { ObDereferenceObject(file); return STATUS_INSUFFICIENT_RESOURCES; }
    s = IoCallDriver(device, irp);
    if (s == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        s = io.Status;
    }
    ObDereferenceObject(file);
    return s;
}

#include "puj_board.h"
// Pujjogatwin owns no raw GPIO pad BAR. The RTL1019 device owns its ACPI GPIO.
VOID CsSstAmpSetGpio(_In_ BOOLEAN On) { UNREFERENCED_PARAMETER(On); }
static VOID CsSstSspMclkMuxGpio() {}
static VOID CsSstDumpPadRange() {}
static VOID CsSstDmicPadDiag() {}
#else
VOID CsSstAmpSetGpio(_In_ BOOLEAN On)
{
    HANDLE key = NULL;
    if (!NT_SUCCESS(CsSstOpenDiagKey(&key)) || !key) { return; }

    // Enabled by default in production; AmpGpioDisable=1 is the escape hatch.
    ULONG disable  = CsSstRegReadDword(key, L"AmpGpioDisable", 0);
    ULONG baseLow  = CsSstRegReadDword(key, L"AmpGpioBase",   0xFD6D0000);
    ULONG padIndex = CsSstRegReadDword(key, L"AmpGpioPad",    52);
    ULONG winSize  = CsSstRegReadDword(key, L"AmpGpioWin",    0x8000);
    if (disable == 1) { ZwClose(key); return; }

    PHYSICAL_ADDRESS pa; pa.QuadPart = baseLow;
    PVOID base = MmMapIoSpaceEx(pa, winSize, PAGE_READWRITE | PAGE_NOCACHE);
    if (!base) {
        CsSstRegWriteDword(key, L"AmpMapStatus", 0xFFFFFFFF);
        ZwClose(key);
        return;
    }
    volatile UCHAR* b = (volatile UCHAR*)base;
    ULONG revid  = READ_REGISTER_ULONG((volatile ULONG*)(b + 0x00));
    ULONG padbar = READ_REGISTER_ULONG((volatile ULONG*)(b + 0x0C)) & 0xFFFF;
    ULONG padOff = padbar + padIndex * 16;
    ULONG dw0Before = 0, dw0After = 0;
    if (padOff + 4 <= winSize) {
        volatile ULONG* pcfg = (volatile ULONG*)(b + padOff);
        dw0Before = READ_REGISTER_ULONG(pcfg);
        // GPIO output high: PMODE=0 (bits 13:10), TXDIS=0 (bit8), RXDIS=1 (bit9),
        // TXSTATE=1 (bit0). Preserve the rest.
        ULONG dw0 = dw0Before;
        dw0 &= ~((ULONG)0x3C00);     // PMODE -> GPIO mode
        dw0 &= ~((ULONG)0x0100);     // GPIOTXDIS=0 -> output enabled
        dw0 |=  (ULONG)0x0200;       // GPIORXDIS=1 -> input disabled
        if (On) { dw0 |= (ULONG)0x0001; }        // GPIOTXSTATE=1 -> amp on (high)
        else    { dw0 &= ~((ULONG)0x0001); }     // GPIOTXSTATE=0 -> amp off (low)
        WRITE_REGISTER_ULONG(pcfg, dw0);
        KeStallExecutionProcessor(5);
        dw0After = READ_REGISTER_ULONG(pcfg);
    }
    MmUnmapIoSpace(base, winSize);

    CsSstRegWriteDword(key, L"AmpMapStatus",  0);
    CsSstRegWriteDword(key, L"AmpRevid",      revid);
    CsSstRegWriteDword(key, L"AmpPadbar",     padbar);
    CsSstRegWriteDword(key, L"AmpPadOff",     padOff);
    CsSstRegWriteDword(key, L"AmpDw0Before",  dw0Before);
    CsSstRegWriteDword(key, L"AmpDw0After",   dw0After);
    ZwClose(key);
    DBGPRINT("amp gpio: on=%u base=0x%x pad=%lu padbar=0x%x dw0 0x%x -> 0x%x",
             (ULONG)On, baseLow, padIndex, padbar, dw0Before, dw0After);
}

// RT5682 codec MCLK: on CML-LP the audio master clock is the SSP_MCLK pad
// (pinctrl pin 91 = GPP_D, pad index 91-68 = 23 in community 1, base 0xFD6D0000).
// Linux muxes it to native function NF1 via pinctrl at boot; Windows has no pinctrl,
// so if coreboot left it in GPIO mode (PMODE=0) the MCLK never reaches the codec and
// its register core stays unclocked (reads 0). This reads the pad's current DW0/DW1
// (diagnostic, always safe) and, only when SspMclkMux!=0, muxes it to the native
// function (PMODE=SspMclkPmode, default NF1) so the SSP0 MCLK is driven to the codec.
// All of base/pad/pmode are registry-tunable so we can correct over SSH. The amp pad
// math (pin120 -> idx52 -> off 0x940) was verified on-silicon; this reuses it.
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID CsSstSspMclkMuxGpio()
{
    HANDLE key = NULL;
    if (!NT_SUCCESS(CsSstOpenDiagKey(&key)) || !key) { return; }

    ULONG baseLow  = CsSstRegReadDword(key, L"SspMclkBase",  0xFD6D0000);
    ULONG padIndex = CsSstRegReadDword(key, L"SspMclkPad",   23);
    ULONG winSize  = CsSstRegReadDword(key, L"SspMclkWin",   0x8000);
    ULONG doMux    = CsSstRegReadDword(key, L"SspMclkMux",   0);   // 0 = read-only
    ULONG pmode    = CsSstRegReadDword(key, L"SspMclkPmode", 1);   // NF1

    PHYSICAL_ADDRESS pa; pa.QuadPart = baseLow;
    PVOID base = MmMapIoSpaceEx(pa, winSize, PAGE_READWRITE | PAGE_NOCACHE);
    if (!base) {
        CsSstRegWriteDword(key, L"SspMclkMapStatus", 0xFFFFFFFF);
        ZwClose(key);
        return;
    }
    volatile UCHAR* b = (volatile UCHAR*)base;
    ULONG padbar = READ_REGISTER_ULONG((volatile ULONG*)(b + 0x0C)) & 0xFFFF;
    ULONG padOff = padbar + padIndex * 16;
    ULONG dw0Before = 0, dw0After = 0, dw1 = 0;
    if (padOff + 8 <= winSize) {
        volatile ULONG* pcfg = (volatile ULONG*)(b + padOff);
        dw0Before = READ_REGISTER_ULONG(pcfg);
        dw1       = READ_REGISTER_ULONG(pcfg + 1);
        dw0After  = dw0Before;
        if (doMux != 0) {
            ULONG dw0 = dw0Before;
            dw0 &= ~((ULONG)0x3C00);                 // clear PMODE (bits 13:10)
            dw0 |=  ((pmode << 10) & (ULONG)0x3C00); // PMODE = native function
            dw0 &= ~((ULONG)0x0100);                 // GPIOTXDIS=0 -> buffer enabled
            WRITE_REGISTER_ULONG(pcfg, dw0);
            KeStallExecutionProcessor(5);
            dw0After = READ_REGISTER_ULONG(pcfg);
        }
    }
    MmUnmapIoSpace(base, winSize);

    CsSstRegWriteDword(key, L"SspMclkMapStatus", 0);
    CsSstRegWriteDword(key, L"SspMclkPadbar",    padbar);
    CsSstRegWriteDword(key, L"SspMclkPadOff",    padOff);
    CsSstRegWriteDword(key, L"SspMclkDw0Before", dw0Before);
    CsSstRegWriteDword(key, L"SspMclkDw0After",  dw0After);
    CsSstRegWriteDword(key, L"SspMclkDw1",       dw1);
    ZwClose(key);
    DBGPRINT("ssp_mclk gpio: pad=%lu padoff=0x%x mux=%lu dw0 0x%x -> 0x%x dw1 0x%x",
             padIndex, padOff, doMux, dw0Before, dw0After, dw1);
}

// SSP0 pin-mux diagnostic: dump PADCFG0 (DW0) for a range of pads in the audio GPIO
// community to locate the SSP0 I2S data/clock pins (TXD/BCLK/FSYNC/RXD) and see whether
// coreboot muxed them to a native function (PMODE bits 13:10 != 0) or left them as GPIO
// (PMODE=0). The SSP_MCLK pad is index 23 (pin 91); the SSP0 signals are near it. Read-only.
// Published as PadNNN = DW0 (NNN = pad index). Range registry-tunable.
static VOID CsSstDumpPadRange()
{
    HANDLE key = NULL;
    if (!NT_SUCCESS(CsSstOpenDiagKey(&key)) || !key) { return; }
    ULONG baseLow = CsSstRegReadDword(key, L"PadDumpBase",  0xFD6D0000);
    ULONG winSize = CsSstRegReadDword(key, L"PadDumpWin",   0x8000);
    ULONG start   = CsSstRegReadDword(key, L"PadDumpStart", 15);
    ULONG count   = CsSstRegReadDword(key, L"PadDumpCount", 42);
    if (count > 64) { count = 64; }

    PHYSICAL_ADDRESS pa; pa.QuadPart = baseLow;
    PVOID base = MmMapIoSpaceEx(pa, winSize, PAGE_READWRITE | PAGE_NOCACHE);
    if (!base) { CsSstRegWriteDword(key, L"PadDumpStatus", 0xFFFFFFFF); ZwClose(key); return; }
    volatile UCHAR* b = (volatile UCHAR*)base;
    ULONG padbar = READ_REGISTER_ULONG((volatile ULONG*)(b + 0x0C)) & 0xFFFF;
    for (ULONG i = 0; i < count; i++) {
        ULONG padIndex = start + i;
        ULONG padOff = padbar + padIndex * 16;
        ULONG dw0 = 0xFFFFFFFF;
        if (padOff + 4 <= winSize) { dw0 = READ_REGISTER_ULONG((volatile ULONG*)(b + padOff)); }
        WCHAR nm[8] = L"Pad000";
        nm[3] = (WCHAR)(L'0' + (padIndex / 100) % 10);
        nm[4] = (WCHAR)(L'0' + (padIndex / 10) % 10);
        nm[5] = (WCHAR)(L'0' + padIndex % 10);
        CsSstRegWriteDword(key, nm, dw0);
    }
    MmUnmapIoSpace(base, winSize);
    CsSstRegWriteDword(key, L"PadDumpStatus", 0);
    CsSstRegWriteDword(key, L"PadDumpPadbar", padbar);
    ZwClose(key);
}

// DMIC pad diagnostic: read the DMIC CLK/DATA pads' PADCFG0 to see if coreboot muxed
// them to native function (PMODE bits 13:10 != 0). If they are in GPIO mode (PMODE=0),
// the DSP's PDM clock never reaches the mics and no capture data comes back. CNL-LP
// pins: DMIC_CLK_1=85, DMIC_DATA_1=86, DMIC_CLK_0=87, DMIC_DATA_0=88 -> community-1
// pad indices 17,18,19,20 (pin-68). Published as DmP00..DmP03 (DW0 for each).
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID CsSstDmicPadDiag()
{
    ULONG winSize = 0x8000;
    PHYSICAL_ADDRESS pa; pa.QuadPart = 0xFD6D0000;
    PVOID base = MmMapIoSpaceEx(pa, winSize, PAGE_READWRITE | PAGE_NOCACHE);
    if (!base) { return; }
    volatile UCHAR* b = (volatile UCHAR*)base;
    ULONG padbar = READ_REGISTER_ULONG((volatile ULONG*)(b + 0x0C)) & 0xFFFF;
    const ULONG pads[4] = { 17, 18, 19, 20 };   // CLK_1, DATA_1, CLK_0, DATA_0
    ULONG dw0[4] = { 0, 0, 0, 0 };
    // Mux controller-1 pins (CLK_1 pad17, DATA_1 pad18) to native NF1 so the DSP's PDM
    // clock/data reach controller 1 (the UEFI only muxed controller 0 here; Linux's
    // pinctrl muxes controller 1). The board's internal mics span BOTH PDM controllers
    // (stock tplg: num_pdm_active=2, 4ch), so controller 1 is REQUIRED - default ON now.
    // Registry DmicMux=0 disables it only for diagnostics.
    ULONG doMux = 1;
    { HANDLE kk = NULL; if (NT_SUCCESS(CsSstOpenDiagKey(&kk)) && kk) {
        doMux = CsSstRegReadDword(kk, L"DmicMux", 1); ZwClose(kk); } }
    for (ULONG i = 0; i < 4; i++) {
        ULONG off = padbar + pads[i] * 16;
        if (off + 4 > winSize) { continue; }
        volatile ULONG* pcfg = (volatile ULONG*)(b + off);
        dw0[i] = READ_REGISTER_ULONG(pcfg);
        if (doMux != 0 && (pads[i] == 17 || pads[i] == 18)) {   // mux controller-1 pads
            ULONG v = dw0[i];
            v &= ~((ULONG)0x3C00);   // clear PMODE
            v |=  ((ULONG)1 << 10);  // PMODE = NF1 (DMIC function)
            v &= ~((ULONG)0x0100);   // GPIOTXDIS=0
            v &= ~((ULONG)0x0200);   // GPIORXDIS=0 (DATA is an input)
            WRITE_REGISTER_ULONG(pcfg, v);
            KeStallExecutionProcessor(5);
            dw0[i] = READ_REGISTER_ULONG(pcfg);
        }
    }
    MmUnmapIoSpace(base, winSize);
    CsSstPublishMemDump(L"DmP", dw0, 4);   // DmP00=CLK_1 DmP01=DATA_1 DmP02=CLK_0 DmP03=DATA_0
    DBGPRINT("dmic pads: CLK1=0x%x DATA1=0x%x CLK0=0x%x DATA0=0x%x", dw0[0], dw0[1], dw0[2], dw0[3]);
}

#endif

// Production bring-up gate with a crash-loop guard. The DSP bring-up now runs
// automatically on every StartDevice (no manual one-shot), but to stay boot-loop
// safe we persist a fail counter: increment it BEFORE touching hardware and reset
// it only after bring-up returns (CsSstBringupSucceeded). If a bugcheck happens
// mid-bring-up, the increment survives; after CSSST_BRINGUP_MAX_FAILS consecutive
// non-completions we stop attempting (fall back to the Layer-A silent path).
// DisableDspBringup=1 is an explicit escape hatch.
#define CSSST_BRINGUP_MAX_FAILS 3

_IRQL_requires_max_(PASSIVE_LEVEL)
static BOOLEAN CsSstShouldRunBringup()
{
    HANDLE key = NULL;
    if (!NT_SUCCESS(CsSstOpenDiagKey(&key))) {
        return FALSE;
    }
    BOOLEAN run = FALSE;
    if (CsSstRegReadDword(key, L"DisableDspBringup", 0) != 1) {
        ULONG fails = CsSstRegReadDword(key, L"BringupFailCount", 0);
        if (fails < CSSST_BRINGUP_MAX_FAILS) {
            CsSstRegWriteDword(key, L"BringupFailCount", fails + 1);  // persist before HW touch
            run = TRUE;
        }
    }
    ZwClose(key);
    return run;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID CsSstBringupSucceeded()
{
    HANDLE key = NULL;
    if (NT_SUCCESS(CsSstOpenDiagKey(&key)) && key) {
        CsSstRegWriteDword(key, L"BringupFailCount", 0);   // reached the end, no bugcheck
        ZwClose(key);
    }
}

//============================================================================
// StartDevice
//============================================================================
_Use_decl_annotations_
NTSTATUS
CsSstStartDevice(PDEVICE_OBJECT DeviceObject, PIRP Irp, PRESOURCELIST ResourceList)
{
    PAGED_CODE();

    DBGPRINT("StartDevice (resource count = %lu)",
             ResourceList ? ResourceList->NumberOfEntries() : 0);

    // Our context is appended after PortCls's device extension (see AddDevice).
    PCSSST_ADAPTER adapter =
        (PCSSST_ADAPTER)((PUCHAR)DeviceObject->DeviceExtension + PORT_CLASS_DEVICE_EXTENSION_SIZE);
    RtlZeroMemory(adapter, sizeof(*adapter));
    adapter->DeviceObject = DeviceObject;
    adapter->Platform     = CsSstPlatformUnknown; // set from the PCI id in StartDevice
    g_CsSstAdapter        = adapter;              // publish for the WaveRT miniport

    ULONG installed = 0;

    // The HDMI endpoint exists only where the DSP topology has an HDMI pipeline (CML, TGL).
    USHORT epDevId = 0;
    const CSSST_PLATFORM_DESC* epPlat =
        NT_SUCCESS(CsSstGetPciDeviceId(DeviceObject, &epDevId)) ? CsSstFindPlatform(epDevId) : NULL;
#ifdef CSSST_BUILD_PUJ
    if (!epPlat || epPlat->Platform != CsSstPlatformAdln || !PujBoardMatches()) {
        g_CsSstAdapter = NULL; return STATUS_NO_SUCH_DEVICE;
    }
#endif
    const BOOLEAN hdmiPlatform =
        (epPlat && (epPlat->Platform == CsSstPlatformCml || epPlat->Platform == CsSstPlatformTgl));

    for (ULONG i = 0; i < g_EndpointCount; i++) {
        const CSSST_ENDPOINT* ep = &g_Endpoints[i];
        PPORT wavePort = NULL;
        PPORT topoPort = NULL;
        if (ep->Hdmi && !hdmiPlatform) { continue; }

        NTSTATUS st = InstallSubdevice(DeviceObject, Irp, ResourceList,
            CLSID_PortWaveRT, ep->WaveName, CreateMiniportWaveRT,
            (PCSSST_ENDPOINT)ep, &wavePort);

        if (NT_SUCCESS(st)) {
            st = InstallSubdevice(DeviceObject, Irp, ResourceList,
                CLSID_PortTopology, ep->TopoName, CreateMiniportTopology,
                (PCSSST_ENDPOINT)ep, &topoPort);
        }

        if (NT_SUCCESS(st)) {
            // Connect along the data flow: render = wave->topo, capture = topo->wave.
            if (!ep->Capture) {
                st = PcRegisterPhysicalConnection(DeviceObject,
                        (PUNKNOWN)wavePort, ep->WaveBridgePin,
                        (PUNKNOWN)topoPort, ep->TopoBridgePin);
            } else {
                st = PcRegisterPhysicalConnection(DeviceObject,
                        (PUNKNOWN)topoPort, ep->TopoBridgePin,
                        (PUNKNOWN)wavePort, ep->WaveBridgePin);
            }
        }

        if (wavePort) { wavePort->Release(); }
        if (topoPort) { topoPort->Release(); }

        if (NT_SUCCESS(st)) {
            installed++;
        } else {
            DBGPRINT("endpoint %ws failed 0x%08x", ep->WaveName, st);
        }
    }

    //
    // Identify the silicon, map the DSP MMIO BAR, create the DSP core.
    // Failure here does not fail StartDevice - the endpoints still enumerate
    // (silent) while the DSP layer is brought up incrementally.
    //
    USHORT devId = 0;
    NTSTATUS idStatus = CsSstGetPciDeviceId(DeviceObject, &devId);
    const CSSST_PLATFORM_DESC* plat = NT_SUCCESS(idStatus) ? CsSstFindPlatform(devId) : NULL;

    HANDLE diag = NULL;
    (VOID)CsSstOpenDiagKey(&diag);

    if (plat) {
        adapter->DeviceId = devId;
        adapter->Platform = plat->Platform;
        DBGPRINT("detected %s (DEV_%04X)", plat->Name, devId);

        // BAR0 = HDA controller regs; BAR4 = DSP regs. In the translated resource
        // list these are memory entries 0 and 1 (64-bit BARs collapse to one each).
        NTSTATUS m0 = CsSstMapMemoryIndex(ResourceList, 0, &adapter->HdaBar, &adapter->HdaBarLen);
        NTSTATUS m1 = CsSstMapMemoryIndex(ResourceList, 1, &adapter->DspBar, &adapter->DspBarLen);
        DBGPRINT("BAR0(HDA)=%p len=0x%x (0x%08x); BAR4(DSP)=%p len=0x%x (0x%08x)",
                 adapter->HdaBar, adapter->HdaBarLen, m0,
                 adapter->DspBar, adapter->DspBarLen, m1);

        // Safe diagnostics (no hardware poking) - readable over SSH.
        if (diag) {
            CsSstRegWriteDword(diag, L"DeviceId", devId);
            CsSstRegWriteDword(diag, L"Platform", plat->Platform);
            CsSstRegWriteDword(diag, L"MapHdaStatus", (ULONG)m0);
            CsSstRegWriteDword(diag, L"MapDspStatus", (ULONG)m1);
            CsSstRegWriteDword(diag, L"HdaBarLen", adapter->HdaBarLen);
            CsSstRegWriteDword(diag, L"DspBarLen", adapter->DspBarLen);
            CsSstRegWriteDword(diag, L"InterruptPresent",
                ResourceList->FindTranslatedEntry(CmResourceTypeInterrupt, 0) ? 1u : 0u);
        }

        if (NT_SUCCESS(m1)) {
            PCSSST_DSP dsp = NULL;
            if (NT_SUCCESS(CsSstDspCreate(adapter, plat, adapter->DspBar, adapter->DspBarLen,
                                          adapter->HdaBar, adapter->HdaBarLen, &dsp))) {
                adapter->Dsp = dsp;

                // DSP bring-up is gated behind a one-shot flag (cleared before we
                // touch hardware). Without the flag we only map BARs + diagnostics.
                // An optional persistent BringupStopStage lets a first firmware load
                // stop early (e.g. 2 = after HDA init) to report diagnostics safely.
                if (CsSstShouldRunBringup()) {
                    // Production default: stage 12 = build the full pipeline but skip
                    // the standalone bring-up test tone, so the WaveRT stream drives
                    // playback. BringupStopStage can still override for debugging.
                    ULONG stopStage = 12;
                    if (diag) { stopStage = CsSstRegReadDword(diag, L"BringupStopStage", 12); }
                    dsp->BringupStopStage = stopStage;

                    DBGPRINT("DSP bring-up (stopStage=%lu) - attempting power-up + fw load", stopStage);
                    NTSTATUS iq = CsSstIpcConnectInterrupt(dsp, ResourceList);
                    NTSTATUS pu = dsp->Platform->Ops->PowerUp(dsp);
                    NTSTATUS fw = NT_SUCCESS(pu) ? dsp->Platform->Ops->LoadBaseFirmware(dsp)
                                                 : STATUS_UNSUCCESSFUL;
                    DBGPRINT("bring-up: irq=0x%08x powerup=0x%08x ADSPCS=0x%08x fw=0x%08x stage=%lu",
                             iq, pu, dsp->LastAdspcs, fw, dsp->BootStage);
                    if (diag) {
                        CsSstRegWriteDword(diag, L"BringupAttempted", 1);
                        CsSstRegWriteDword(diag, L"IrqStatus", (ULONG)iq);
                        CsSstRegWriteDword(diag, L"PowerUpStatus", (ULONG)pu);
                        CsSstRegWriteDword(diag, L"LastAdspcs", dsp->LastAdspcs);
                        CsSstRegWriteDword(diag, L"FwStatus", (ULONG)fw);
                        // cAVS 1.8 firmware-load progress + register snapshots.
                        CsSstRegWriteDword(diag, L"BootStage", dsp->BootStage);
                        CsSstRegWriteDword(diag, L"HdaGcap", dsp->HdaGcap);
                        CsSstRegWriteDword(diag, L"HdaStreamBase", dsp->HdaStreamBase);
                        CsSstRegWriteDword(diag, L"HdaSpbBase", dsp->HdaSpbBase);
                        CsSstRegWriteDword(diag, L"DiagHipcida", dsp->DiagHipcida);
                        CsSstRegWriteDword(diag, L"DiagRomStatus", dsp->DiagRomStatus);
                        CsSstRegWriteDword(diag, L"DiagFwStatus", dsp->DiagFwStatus);
                        CsSstRegWriteDword(diag, L"DiagErrorCode", dsp->DiagErrorCode);
                        CsSstRegWriteDword(diag, L"DiagSdLpib", dsp->DiagSdLpib);
                        CsSstRegWriteDword(diag, L"DiagSdCtlSts", dsp->DiagSdCtlSts);
                        // SOF IPC: firmware boot notification (FW_READY) snapshot.
                        CsSstRegWriteDword(diag, L"FwReadyReceived", dsp->FwReadyReceived ? 1u : 0u);
                        CsSstRegWriteDword(diag, L"DiagIpcPrimary", dsp->DiagIpcPrimary);
                        CsSstRegWriteDword(diag, L"DiagIpcExt", dsp->DiagIpcExt);
                        // Parsed sof_ipc_fw_ready (version + IPC mailbox table).
                        CsSstRegWriteDword(diag, L"DiagFwReadyCmd", dsp->DiagFwReadyCmd);
                        CsSstRegWriteDword(diag, L"DiagFwVerMajMin", dsp->DiagFwVerMajMin);
                        CsSstRegWriteDword(diag, L"DiagFwVerMicBld", dsp->DiagFwVerMicBld);
                        CsSstRegWriteDword(diag, L"DiagFwAbi", dsp->DiagFwAbi);
                        CsSstRegWriteDword(diag, L"SofDspBox", dsp->SofDspBoxOffset);
                        CsSstRegWriteDword(diag, L"SofHostBox", dsp->SofHostBoxOffset);
                        CsSstRegWriteDword(diag, L"SofDspBoxSize", dsp->SofDspBoxSize);
                        CsSstRegWriteDword(diag, L"SofHostBoxSize", dsp->SofHostBoxSize);
                        CsSstRegWriteDword(diag, L"SofStreamBox", dsp->SofStreamBoxOffset);
                        CsSstRegWriteDword(diag, L"SofStreamBoxSize", dsp->SofStreamBoxSize);
                        // First host->DSP IPC round-trip (PM_CTX_SIZE probe).
                        CsSstRegWriteDword(diag, L"IpcTestStatus", dsp->DiagIpcTestStatus);
                        CsSstRegWriteDword(diag, L"IpcTestReplyCmd", dsp->DiagIpcTestReplyCmd);
                        CsSstRegWriteDword(diag, L"IpcTestError", (ULONG)dsp->DiagIpcTestError);
                        // SOF topology (.tplg) inventory.
                        CsSstRegWriteDword(diag, L"TplgStatus", dsp->TplgStatus);
                        CsSstRegWriteDword(diag, L"TplgSize", dsp->TplgSize);
                        CsSstRegWriteDword(diag, L"TplgWidgets", dsp->TplgWidgets);
                        CsSstRegWriteDword(diag, L"TplgPcms", dsp->TplgPcms);
                        CsSstRegWriteDword(diag, L"TplgDaiLinks", dsp->TplgDaiLinks);
                        CsSstRegWriteDword(diag, L"TplgGraphs", dsp->TplgGraphs);
                        // SOF topology IPC replay (pipeline build).
                        CsSstRegWriteDword(diag, L"ReplayStatus", dsp->ReplayStatus);
                        CsSstRegWriteDword(diag, L"ReplayCount", dsp->ReplayCount);
                        CsSstRegWriteDword(diag, L"ReplayOk", dsp->ReplayOk);
                        CsSstRegWriteDword(diag, L"ReplayFailIndex", dsp->ReplayFailIndex);
                        CsSstRegWriteDword(diag, L"ReplayFailError", (ULONG)dsp->ReplayFailError);
                        CsSstRegWriteDword(diag, L"ReplayFailReplyCmd", dsp->ReplayFailReplyCmd);
                        // Stream start (test tone).
                        CsSstRegWriteDword(diag, L"StreamHdaStatus", dsp->StreamHdaStatus);
                        CsSstRegWriteDword(diag, L"StreamPcmError", (ULONG)dsp->StreamPcmError);
                        CsSstRegWriteDword(diag, L"StreamTrigError", (ULONG)dsp->StreamTrigError);
                        CsSstRegWriteDword(diag, L"StreamState", dsp->StreamState);
                        CsSstRegWriteDword(diag, L"SofPosnOffset", dsp->SofPosnOffset);
                        CsSstRegWriteDword(diag, L"DiagHostPosn", dsp->DiagHostPosn);
                        CsSstRegWriteDword(diag, L"DiagDaiPosn", dsp->DiagDaiPosn);
                        CsSstRegWriteDword(diag, L"StreamDaiError", (ULONG)dsp->StreamDaiError);
                        CsSstRegWriteDword(diag, L"DiagHostPosn3", dsp->DiagHostPosn3);
                        CsSstRegWriteDword(diag, L"DiagDaiPosn3", dsp->DiagDaiPosn3);
                        CsSstRegWriteDword(diag, L"DiagNotifyCount", dsp->DiagNotifyCount);
                        CsSstRegWriteDword(diag, L"DiagFwPanic", dsp->DiagFwPanic);
                        CsSstRegWriteDword(diag, L"DiagStreamLpib", dsp->DiagStreamLpib);
                        CsSstRegWriteDword(diag, L"DiagSsp0MclkErr", (ULONG)dsp->DiagSsp0MclkErr);
                    }
                    // Reached the end of bring-up without a bugcheck: clear the
                    // crash-loop fail counter so the next boot runs normally.
                    CsSstBringupSucceeded();
                } else {
                    DBGPRINT("DSP bring-up skipped (disabled or fail-count exceeded) - Layer A only");
                    if (diag) { CsSstRegWriteDword(diag, L"BringupAttempted", 0); }
                }
            }
        } else {
            DBGPRINT("DSP BAR (BAR4) map failed 0x%08x", m1);
        }
    } else {
        DBGPRINT("unsupported/unknown PCI device id 0x%04x (query 0x%08x)", devId, idStatus);
        if (diag) { CsSstRegWriteDword(diag, L"DeviceId", devId); CsSstRegWriteDword(diag, L"Unsupported", 1); }
    }

    if (diag) { ZwClose(diag); }

    // Initialize the speaker amplifier GPIO to a known OFF (idle) state. The amp is
    // now powered per-stream: the DSP stream start/stop drives SD_MODE high/low so the
    // amp only draws power while audio plays. AmpGpioDisable=1 opts out.
    CsSstAmpSetGpio(FALSE);

    // Read (and optionally mux to native NF1) the SSP_MCLK pad so the RT5682 codec
    // gets its master clock. Diagnostic-only until SspMclkMux=1 is set in the registry.
    CsSstSspMclkMuxGpio();

    // Dump the SSP0 I2S pad range (diagnostic): is TXD/BCLK/FSYNC muxed native, or GPIO?
    CsSstDumpPadRange();

    // Read the DMIC CLK/DATA pad mux (diagnostic): if not native, the PDM clock never
    // reaches the mics (explains capture running but producing no data).
    CsSstDmicPadDiag();

    // Register adapter power management so the DSP is re-initialized on D0 entry after
    // the cold-boot D0->D3->D0 transition (D3 powers the DSP down) - before any stream,
    // so the first sound is clean. Non-fatal (stream-start recovery still backstops it).
    (VOID)CsSstRegisterAdapterPower(DeviceObject);

    // Start the headset jack-detect + HDMI presence watcher (TGL only - the Headphones +
    // headset-mic-jack endpoints and their port-events exist there). It fires JACKINFOCHANGE on
    // both ports on plug/unplug so Windows auto show/hides them and switches the default in+out.
    // Validated on Volta (real jack, both directions). Default ON; HKLM\SOFTWARE\tglrt5682\
    // JackWatch=0 / HdmiWatch=0 disable each (kept as safety knobs - a malformed automation
    // table once crashed portcls.sys 0x7E, long since fixed with the DEFINE_PCAUTOMATION_TABLE_*
    // macro).
    if ((adapter->Platform == CsSstPlatformTgl || adapter->Platform == CsSstPlatformAdln) &&
        (CsSstDiagReadDword(L"JackWatch", 1) != 0 || CsSstDiagReadDword(L"HdmiWatch", 1) != 0)) {
        adapter->LastJackState = -1;   // unknown -> the first poll always fires an event
        KeInitializeEvent(&adapter->JackStop, NotificationEvent, FALSE);
        HANDLE th = NULL;
        OBJECT_ATTRIBUTES toa;
        InitializeObjectAttributes(&toa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(PsCreateSystemThread(&th, THREAD_ALL_ACCESS, &toa, NULL, NULL,
                                            CsSstJackWatchThread, adapter)) && th) {
            (VOID)ObReferenceObjectByHandle(th, SYNCHRONIZE, *PsThreadType, KernelMode,
                                            &adapter->JackThread, NULL);
            ZwClose(th);
        }
    }

    // CML: one watcher thread does both the headset jack poll (HeadsetJack, published by the
    // cmlrt5682ctl; gated JackWatch, default 1) and the on-demand test triggers (CmlToneNow
    // etc.). Gated CmlToneWatch (default 1). Uses JackThread/JackStop (TGL's thread is separate).
    if (adapter->Platform == CsSstPlatformCml && CsSstDiagReadDword(L"CmlToneWatch", 1) != 0) {
        adapter->LastJackState = -1;   // unknown -> the first jack poll always fires an event
        KeInitializeEvent(&adapter->JackStop, NotificationEvent, FALSE);
        HANDLE th = NULL;
        OBJECT_ATTRIBUTES toa;
        InitializeObjectAttributes(&toa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(PsCreateSystemThread(&th, THREAD_ALL_ACCESS, &toa, NULL, NULL,
                                            CsSstToneWatchThread, adapter)) && th) {
            (VOID)ObReferenceObjectByHandle(th, SYNCHRONIZE, *PsThreadType, KernelMode,
                                            &adapter->JackThread, NULL);
            ZwClose(th);
        }
    }


    // Teardown (unmap BARs / power down + destroy the DSP) runs on IRP_MN_REMOVE_DEVICE
    // via the CsSstPnpDispatch hook installed in DriverEntry - see CsSstTeardown above.

    // Succeed as long as at least one endpoint came up.
    return installed > 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}
