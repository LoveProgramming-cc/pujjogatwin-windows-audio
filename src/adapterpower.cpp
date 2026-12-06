/*++
    adapterpower.cpp - PortCls adapter power management.

    See adapterpower.h. On D0 entry from a lower power state, re-initialize the DSP
    (it loses power/firmware in D3) so streams - including the boot chime - find a
    healthy DSP instead of triggering a mid-stream rebuild.
--*/
#include "adapterpower.h"
#include "dsp/sst_dsp.h"

STDMETHODIMP
CAdapterPower::NonDelegatingQueryInterface(_In_ REFIID Interface, _COM_Outptr_ PVOID* Object)
{
    PAGED_CODE();
    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = (PVOID)(PUNKNOWN)(IAdapterPowerManagement*)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IAdapterPowerManagement)) {
        *Object = (PVOID)(IAdapterPowerManagement*)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IAdapterPowerManagement2)) {
        *Object = (PVOID)(IAdapterPowerManagement2*)this;
    } else {
        *Object = NULL;
    }
    if (*Object) { ((PUNKNOWN)*Object)->AddRef(); return STATUS_SUCCESS; }
    return STATUS_INVALID_PARAMETER;
}

STDMETHODIMP_(NTSTATUS)
CAdapterPower::QueryDeviceCapabilities(_In_ PDEVICE_CAPABILITIES PowerDeviceCaps)
{
    UNREFERENCED_PARAMETER(PowerDeviceCaps);
    return STATUS_SUCCESS;   // accept the system-provided capabilities
}

STDMETHODIMP_(NTSTATUS)
CAdapterPower::QueryPowerChangeState(_In_ POWER_STATE NewStateQuery)
{
    UNREFERENCED_PARAMETER(NewStateQuery);
    return STATUS_SUCCESS;   // all device power states are acceptable
}

// Power/stream log (gated PwrLog, default 0). A 32-entry ring published as REG_BINARY
// PwrRing (NOT PwrLog: that name is the DWORD switch), plus PwrCount = {D0 entries, D3 entries,
// total entries}. Entry = 4 ULONGs:
//   transition: {time ms, sys<<16 | prev<<8 | new, jack<<16 | vol+mute+geo, newstream<<16 | setstate}
//               (entry-point counts since the previous transition)
//   event:      {time ms, 0xEE<<24 | type<<16, A, B} (CSSST_PWREV_*)
// Used to find the source of the repeated DSP re-inits during Modern Standby (Kled, 2026-10-28).
#define CSSST_PWRLOG_N 32
static volatile LONG g_PwrNote[CSSST_PWRNOTE_COUNT];
static LONG g_PwrNoteLast[CSSST_PWRNOTE_COUNT];
static ULONG g_PwrLog[CSSST_PWRLOG_N][4];
static ULONG g_PwrLogIdx, g_PwrD0, g_PwrD3;

static VOID CsSstPwrLogPublish(VOID)
{
    CsSstPublishBinary(L"PwrRing", g_PwrLog, sizeof(g_PwrLog));
    ULONG c[3] = { g_PwrD0, g_PwrD3, g_PwrLogIdx };
    CsSstPublishMemDump(L"PwrCount", c, 3);
}

VOID CsSstPwrEvent(_In_ ULONG Type, _In_ ULONG A, _In_ ULONG B)
{
    if (CsSstDiagReadDword(L"PwrLog", 0) == 0) { return; }
    ULONG* e = g_PwrLog[g_PwrLogIdx % CSSST_PWRLOG_N];
    e[0] = (ULONG)(KeQueryInterruptTime() / 10000);
    e[1] = (0xEEu << 24) | ((Type & 0xFF) << 16);
    e[2] = A;
    e[3] = B;
    g_PwrLogIdx++;
    CsSstPwrLogPublish();
}

VOID CsSstPwrNote(_In_ ULONG Kind)
{
    if (Kind < CSSST_PWRNOTE_COUNT) { InterlockedIncrement(&g_PwrNote[Kind]); }
}

static VOID CsSstPwrLog(_In_ DEVICE_POWER_STATE PrevDev, _In_ DEVICE_POWER_STATE NewDev,
                        _In_ SYSTEM_POWER_STATE NewSys)
{
    if (CsSstDiagReadDword(L"PwrLog", 0) == 0) { return; }
    ULONG d[CSSST_PWRNOTE_COUNT];
    for (ULONG i = 0; i < CSSST_PWRNOTE_COUNT; i++) {
        LONG now = g_PwrNote[i];
        d[i] = (ULONG)(now - g_PwrNoteLast[i]);
        g_PwrNoteLast[i] = now;
    }
    if (NewDev == PowerDeviceD0) { g_PwrD0++; } else { g_PwrD3++; }
    ULONG* e = g_PwrLog[g_PwrLogIdx % CSSST_PWRLOG_N];
    e[0] = (ULONG)(KeQueryInterruptTime() / 10000);                       // ms since boot
    e[1] = ((ULONG)NewSys << 16) | ((ULONG)PrevDev << 8) | (ULONG)NewDev;  // sys | prev | new
    e[2] = (min(d[CSSST_PWRNOTE_JACK], 0xFFFFu) << 16) |                   // jack | volume+mute+geometry
           min(d[CSSST_PWRNOTE_VOLUME] + d[CSSST_PWRNOTE_MUTE] + d[CSSST_PWRNOTE_GEOMETRY], 0xFFFFu);
    e[3] = (min(d[CSSST_PWRNOTE_NEWSTREAM], 0xFFFFu) << 16) |              // new stream | set state
           min(d[CSSST_PWRNOTE_SETSTATE], 0xFFFFu);
    g_PwrLogIdx++;
    CsSstPwrLogPublish();
}

STDMETHODIMP_(void)
CAdapterPower::PowerChangeState(_In_ POWER_STATE NewState)
{
    ChangeState(NewState.DeviceState, PowerSystemUnspecified);
}

STDMETHODIMP_(void)
CAdapterPower::PowerChangeState2(_In_ DEVICE_POWER_STATE NewDeviceState,
                                 _In_ SYSTEM_POWER_STATE NewSystemState)
{
    ChangeState(NewDeviceState, NewSystemState);
}

VOID
CAdapterPower::ChangeState(_In_ DEVICE_POWER_STATE NewDev, _In_ SYSTEM_POWER_STATE NewSys)
{
    DEVICE_POWER_STATE newDev = NewDev;
    CsSstPwrLog(m_PrevState, NewDev, NewSys);
    // A device already in runtime D3 can subsequently enter system sleep.
    if (NewSys >= PowerSystemSleeping1 && NewSys <= PowerSystemHibernate) {
        m_S0IdleDown = FALSE;
    }

    // Returning to D0 from a lower-power state (D1/D2/D3): the DSP lost power, so
    // re-initialize it now (before any stream). PowerChangeState is PASSIVE_LEVEL.
    if (newDev == PowerDeviceD0 && m_PrevState != PowerDeviceD0) {
        PCSSST_ADAPTER adapter = CsSstGetAdapter();
        // After a Modern Standby (S0-idle) power-down, defer the re-init to the next stream
        // start (gated CmlS0IdleLazyReinit, default 1). Re-initializing here (~1 s firmware
        // load inside the D0 callback) put the device into a D3 -> D0 (~130 ms) loop every
        // ~2.2 s for the whole standby (Kled, 2026-10-28); without it the device stays in D3.
        if (adapter && adapter->Dsp && m_S0IdleDown &&
            CsSstDiagReadDword(L"CmlS0IdleLazyReinit", 1) != 0) {
            ((PCSSST_DSP)adapter->Dsp)->ReinitPending = TRUE;
            CsSstPwrEvent(CSSST_PWREV_REINIT_DEFERRED, 0, 0);
        } else if (adapter && adapter->Dsp) {
            NTSTATUS st = CsSstDspEnsureReady((PCSSST_DSP)adapter->Dsp);
            if (!NT_SUCCESS(st)) { ((PCSSST_DSP)adapter->Dsp)->ReinitPending = TRUE; }
            DBGPRINT("adapter power: D0 entry (from %d) -> DSP ensure-ready 0x%08x",
                     (int)m_PrevState, st);
        }
    }
    // Leaving D0 for a low-power state (system sleep -> D3): put the DSP cores into reset /
    // power the ADSP down. Leaving it running across S3 hangs the (coreboot) firmware resume
    // - the box wakes to a black screen needing a hard power cycle. Verified: with this
    // driver disabled, S3 resume works; so our DSP must power down on suspend.
    if (newDev != PowerDeviceD0 && m_PrevState == PowerDeviceD0) {
        PCSSST_ADAPTER adapter = CsSstGetAdapter();
        if (adapter && adapter->Dsp) {
            NTSTATUS st = CsSstDspSuspend((PCSSST_DSP)adapter->Dsp);
            // S0 idle (Modern Standby): also shut the HDA controller down, as Linux does - the
            // DSP power-down alone woke the device back to D0 ~130 ms later. Gated
            // CmlS0IdleCtrlReset (default 1). System sleep (S3) keeps the validated sequence.
            m_S0IdleDown = (NewSys == PowerSystemWorking);
            if (m_S0IdleDown && CsSstDiagReadDword(L"CmlS0IdleCtrlReset", 1) != 0) {
                CsSstDspIdleQuiesceController((PCSSST_DSP)adapter->Dsp);
            }
            DBGPRINT("adapter power: D%d (suspend) -> DSP power-down 0x%08x",
                     (int)newDev - 1, st);
        }
    }
    m_PrevState = newDev;
}

NTSTATUS
CsSstRegisterAdapterPower(_In_ PDEVICE_OBJECT DeviceObject)
{
    PAGED_CODE();
    CAdapterPower* obj = new (NonPagedPoolNx, CSSST_POOLTAG) CAdapterPower(NULL);
    if (!obj) { return STATUS_INSUFFICIENT_RESOURCES; }
    obj->AddRef();
    NTSTATUS status = PcRegisterAdapterPowerManagement((PUNKNOWN)(IAdapterPowerManagement*)obj,
                                                       DeviceObject);
    obj->Release();   // PortCls holds its own reference on success
    DBGPRINT("adapter power: register -> 0x%08x", status);
    return status;
}
