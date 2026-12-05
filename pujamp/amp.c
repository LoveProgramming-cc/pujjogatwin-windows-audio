#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <gpio.h>
#include "interface.h"
#include "puj_board.h"

typedef struct { WDFIOTARGET pin; } AMP;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AMP, AmpContext)
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AddAmp;
EVT_WDF_DEVICE_PREPARE_HARDWARE PrepareAmp;
EVT_WDF_DEVICE_RELEASE_HARDWARE ReleaseAmp;
EVT_WDF_DEVICE_D0_ENTRY AmpD0Entry;
EVT_WDF_DEVICE_D0_EXIT AmpD0Exit;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL AmpRequest;

static NTSTATUS SetPin(WDFDEVICE device, UCHAR value)
{
    WDFIOTARGET pin = AmpContext(device)->pin;
    WDF_MEMORY_DESCRIPTOR buffer;
    WDF_REQUEST_SEND_OPTIONS options;
    if (!pin) return STATUS_DEVICE_NOT_READY;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&buffer, &value, sizeof(value));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(500));
    return WdfIoTargetSendIoctlSynchronously(pin, NULL, IOCTL_GPIO_WRITE_PINS,
                                            &buffer, NULL, &options, NULL);
}

NTSTATUS PrepareAmp(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(raw);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR gpio = NULL;
    for (ULONG i = 0; i < WdfCmResourceListGetCount(translated); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(translated, i);
        if (r && r->Type == CmResourceTypeConnection &&
            r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
            r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
            if (gpio) return STATUS_DEVICE_CONFIGURATION_ERROR;
            gpio = r;
        }
    }
    if (!gpio) return STATUS_DEVICE_CONFIGURATION_ERROR;
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
    NTSTATUS s = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path, gpio->u.Connection.IdLowPart,
                                                 gpio->u.Connection.IdHighPart);
    if (!NT_SUCCESS(s)) return s;
    WDFIOTARGET target;
    s = WdfIoTargetCreate(device, WDF_NO_OBJECT_ATTRIBUTES, &target);
    if (!NT_SUCCESS(s)) return s;
    WDF_IO_TARGET_OPEN_PARAMS open;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, GENERIC_WRITE);
    s = WdfIoTargetOpen(target, &open);
    if (!NT_SUCCESS(s)) { WdfObjectDelete(target); return s; }
    AmpContext(device)->pin = target;
    return STATUS_SUCCESS;
}

NTSTATUS ReleaseAmp(WDFDEVICE device, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    if (AmpContext(device)->pin) {
        WdfObjectDelete(AmpContext(device)->pin);
        AmpContext(device)->pin = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS AmpD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE previous)
{ UNREFERENCED_PARAMETER(previous); return SetPin(dev, 0); }

NTSTATUS AmpD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE next)
{ UNREFERENCED_PARAMETER(next); return SetPin(dev, 0); }

VOID AmpRequest(WDFQUEUE queue, WDFREQUEST request, size_t out, size_t in, ULONG ioctl)
{
    UNREFERENCED_PARAMETER(out);
    UCHAR *value;
    NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
    if (ioctl == IOCTL_PUJ_AMP_POWER && in == 1) {
        s = WdfRequestRetrieveInputBuffer(request, 1, (PVOID*)&value, NULL);
        if (NT_SUCCESS(s)) {
            s = *value <= 1 ? SetPin(WdfIoQueueGetDevice(queue), *value) : STATUS_INVALID_PARAMETER;
        }
    }
    WdfRequestComplete(request, s);
}

NTSTATUS AddAmp(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    if (!PujBoardMatches()) return STATUS_NO_SUCH_DEVICE;
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDevicePrepareHardware = PrepareAmp;
    power.EvtDeviceReleaseHardware = ReleaseAmp;
    power.EvtDeviceD0Entry = AmpD0Entry;
    power.EvtDeviceD0Exit = AmpD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &power);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, AMP);
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    WDFDEVICE dev;
    NTSTATUS s = WdfDeviceCreate(&init, &attr, &dev);
    if (!NT_SUCCESS(s)) return s;
    WDF_IO_QUEUE_CONFIG queue;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.EvtIoInternalDeviceControl = AmpRequest;
    s = WdfIoQueueCreate(dev, &queue, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(s)) return s;
    return WdfDeviceCreateDeviceInterface(dev, &PujAmpInterface, NULL);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING key)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AddAmp);
    return WdfDriverCreate(driver, key, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
