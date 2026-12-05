/*++
    adapterpower.h - PortCls adapter power management (IAdapterPowerManagement).

    Re-initializes the cAVS DSP when the device returns to D0 from a lower power
    state. On a cold boot the device transitions D0->D3->D0 and D3 cuts power to
    the DSP core (firmware/pipeline lost); without this the DSP stays dead until a
    reboot. Handling D0 entry here re-inits the DSP BEFORE any stream, so the first
    sound (the startup chime) is clean - the stream-start recovery (CsSstDspEnsureReady)
    remains as a lazy safety net.
--*/
#ifndef _CSSST_ADAPTERPOWER_H_
#define _CSSST_ADAPTERPOWER_H_

#include "common.h"
#include "adapter.h"
#include <portcls.h>
#include <stdunk.h>

// IAdapterPowerManagement2: PortCls then calls PowerChangeState2, which also carries the
// SYSTEM power state - distinguishes a D3 for system sleep (S3) from a D3 while the system
// stays in S0 (Modern Standby / runtime idle).
class CAdapterPower :
    public IAdapterPowerManagement2,
    public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CAdapterPower);
    ~CAdapterPower() {}

    IMP_IAdapterPowerManagement;
    STDMETHODIMP_(void) PowerChangeState2(_In_ DEVICE_POWER_STATE NewDeviceState,
                                          _In_ SYSTEM_POWER_STATE NewSystemState);

private:
    VOID ChangeState(_In_ DEVICE_POWER_STATE NewDev, _In_ SYSTEM_POWER_STATE NewSys);
    DEVICE_POWER_STATE m_PrevState = PowerDeviceD0;
    BOOLEAN            m_S0IdleDown = FALSE;   // last D3 powered the DSP down with the system in S0
};

// Create the power-management object and register it with PortCls for this device.
NTSTATUS CsSstRegisterAdapterPower(_In_ PDEVICE_OBJECT DeviceObject);

#endif // _CSSST_ADAPTERPOWER_H_
