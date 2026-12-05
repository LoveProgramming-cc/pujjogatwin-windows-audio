/*++
    minwavert.h - WaveRT miniport + stream (render and capture).

    Structure follows Microsoft's SYSVAD WaveRT sample (no sample code is included).
    The WaveRT cyclic buffer is streamed to/from the DSP over HD-Audio host DMA.
--*/
#ifndef _CSSST_MINWAVERT_H_
#define _CSSST_MINWAVERT_H_

#include "common.h"
#include "adapter.h"
#include "endpoints.h"
#include <stdunk.h>

#define MAX_NOTIFICATION_EVENTS 4

// ---------------------------------------------------------------------------
// CMiniportWaveRTStream
// ---------------------------------------------------------------------------
class CMiniportWaveRTStream :
    public IMiniportWaveRTStreamNotification,
    public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMiniportWaveRTStream);
    ~CMiniportWaveRTStream();

    NTSTATUS Init(
        _In_ class CMiniportWaveRT* Miniport,
        _In_ PPORTWAVERTSTREAM      PortStream,
        _In_ ULONG                  Pin,
        _In_ BOOLEAN                Capture,
        _In_ PKSDATAFORMAT          DataFormat);

    // IMiniportWaveRTStream
    STDMETHODIMP_(NTSTATUS) AllocateAudioBuffer(_In_ ULONG RequestedSize,
        _Out_ PMDL* Mdl, _Out_ ULONG* ActualSize, _Out_ ULONG* OffsetFromFirstPage,
        _Out_ MEMORY_CACHING_TYPE* CacheType);
    STDMETHODIMP_(VOID) FreeAudioBuffer(_In_opt_ PMDL Mdl, _In_ ULONG Size);
    STDMETHODIMP_(NTSTATUS) GetPosition(_Out_ PKSAUDIO_POSITION Position);
    STDMETHODIMP_(NTSTATUS) SetFormat(_In_ PKSDATAFORMAT DataFormat);
    STDMETHODIMP_(NTSTATUS) SetState(_In_ KSSTATE State);
    STDMETHODIMP_(VOID) GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY* Latency);
    STDMETHODIMP_(NTSTATUS) GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER* Register);
    STDMETHODIMP_(NTSTATUS) GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER* Register);

    // IMiniportWaveRTStreamNotification
    STDMETHODIMP_(NTSTATUS) AllocateBufferWithNotification(_In_ ULONG NotificationCount,
        _In_ ULONG RequestedSize, _Out_ PMDL* Mdl, _Out_ ULONG* ActualSize,
        _Out_ ULONG* OffsetFromFirstPage, _Out_ MEMORY_CACHING_TYPE* CacheType);
    STDMETHODIMP_(VOID) FreeBufferWithNotification(_In_opt_ PMDL Mdl, _In_ ULONG Size);
    STDMETHODIMP_(NTSTATUS) RegisterNotificationEvent(_In_ PKEVENT Event);
    STDMETHODIMP_(NTSTATUS) UnregisterNotificationEvent(_In_ PKEVENT Event);

private:
    NTSTATUS AllocateBufferCommon(ULONG RequestedSize, PMDL* Mdl, ULONG* ActualSize,
        ULONG* OffsetFromFirstPage, MEMORY_CACHING_TYPE* CacheType);
    VOID StartTimer();
    VOID StopTimer();
    VOID OnTimer();
    VOID StopDspRender(_In_ struct _CSSST_DSP* Dsp);
    // DSP capture ownership (one pipeline). PASSIVE_LEVEL, dsp->CapLock held.
    VOID StartDspCapture(_In_ struct _CSSST_DSP* Dsp);
    VOID StopDspCapture(_In_ struct _CSSST_DSP* Dsp);
    static VOID SetCaptureOwner(_In_ struct _CSSST_DSP* Dsp, _In_opt_ CMiniportWaveRTStream* Owner);
    static KDEFERRED_ROUTINE TimerDpc;

    class CMiniportWaveRT* m_pMiniport      = nullptr;
    PPORTWAVERTSTREAM      m_pPortStream    = nullptr;
    PMDL                   m_pMdl           = nullptr;
    PBYTE                  m_pBuffer        = nullptr;  // mapped system VA
    ULONG                  m_ulBufferSize   = 0;        // bytes
    ULONG                  m_ulNotifyCount  = 0;
    ULONG                  m_ulNotifyBytes  = 0;        // bytes per notification
    ULONG                  m_ulByteRate     = 0;        // bytes/sec of the format
    ULONG                  m_ulRate         = 0;        // samples/sec
    USHORT                 m_usChannels     = 0;
    USHORT                 m_usBits         = 0;        // bits per sample (container)
    ULONG                  m_ulPin          = 0;
    BOOLEAN                m_bCapture       = FALSE;
    BOOLEAN                m_bDspStream     = FALSE;    // this render stream drives the DSP
    BOOLEAN                m_bHdmi          = FALSE;    // HDMI endpoint: drives the DSP HDMI pipeline
    KSSTATE                m_State          = KSSTATE_STOP;

    // simulated position engine
    ULONGLONG              m_ullStart100ns  = 0;        // interrupt time at RUN
    ULONGLONG              m_ullPlayBytes   = 0;        // monotonic consumed bytes
    KTIMER                 m_Timer{};
    KDPC                   m_Dpc{};

    // notification events
    KSPIN_LOCK             m_EventLock{};
    PKEVENT                m_Events[MAX_NOTIFICATION_EVENTS]{};
};
typedef CMiniportWaveRTStream* PCMiniportWaveRTStream;

// ---------------------------------------------------------------------------
// CMiniportWaveRT
// ---------------------------------------------------------------------------
class CMiniportWaveRT :
    public IMiniportWaveRT,
    public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMiniportWaveRT);
    ~CMiniportWaveRT();

    VOID SetEndpoint(_In_ PCSSST_ENDPOINT Endpoint) { m_pEndpoint = Endpoint; }
    PCSSST_ENDPOINT GetEndpoint() { return m_pEndpoint; }

    // IMiniport
    STDMETHODIMP_(NTSTATUS) GetDescription(_Out_ PPCFILTER_DESCRIPTOR* Description);
    STDMETHODIMP_(NTSTATUS) DataRangeIntersection(_In_ ULONG PinId,
        _In_ PKSDATARANGE DataRange, _In_ PKSDATARANGE MatchingDataRange,
        _In_ ULONG OutputBufferLength, _Out_opt_ PVOID ResultantFormat,
        _Out_ PULONG ResultantFormatLength);

    // IMiniportWaveRT
    STDMETHODIMP_(NTSTATUS) Init(_In_ PUNKNOWN UnknownAdapter,
        _In_ PRESOURCELIST ResourceList, _In_ PPORTWAVERT Port);
    STDMETHODIMP_(NTSTATUS) NewStream(_Out_ PMINIPORTWAVERTSTREAM* Stream,
        _In_ PPORTWAVERTSTREAM PortStream, _In_ ULONG Pin, _In_ BOOLEAN Capture,
        _In_ PKSDATAFORMAT DataFormat);
    STDMETHODIMP_(NTSTATUS) GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION DmaDeviceDescription);

private:
    PCSSST_ENDPOINT m_pEndpoint = nullptr;
    PPORTWAVERT     m_pPort     = nullptr;
};
typedef CMiniportWaveRT* PCMiniportWaveRT;

// factory used by the adapter
NTSTATUS CreateMiniportWaveRT(_Out_ PUNKNOWN* Unknown, _In_opt_ PUNKNOWN UnknownOuter,
    _In_ POOL_TYPE PoolType, _In_ PCSSST_ENDPOINT Endpoint);

#endif // _CSSST_MINWAVERT_H_
