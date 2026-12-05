/*++
    minwavert.cpp - WaveRT miniport + stream (render and capture).

    Structure follows Microsoft's SYSVAD WaveRT sample (no sample code is included).
    The WaveRT cyclic buffer is streamed to/from the DSP over HD-Audio host DMA.
--*/
#include "minwavert.h"
#include "dsp/sst_dsp.h"
#include "dsp/sof_ipc.h"
#include <ksmedia.h>

// NB: no code_seg("PAGE") - the stream runtime (SetState/GetPosition/timer DPC)
// runs at DISPATCH_LEVEL and must stay non-pageable. PAGED_CODE() still guards
// the passive-level miniport methods individually.

//============================================================================
// Data ranges / filter descriptor
//============================================================================
static KSDATARANGE_AUDIO PinDataRangesStream[] =
{
    {
        {
            sizeof(KSDATARANGE_AUDIO), 0, 0, 0,
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
            STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
        },
        CSSST_CHANNELS,     // MaximumChannels
        8,                  // MinimumBitsPerSample
        32,                 // MaximumBitsPerSample
        8000,               // MinimumSampleFrequency
        192000              // MaximumSampleFrequency
    }
};
static PKSDATARANGE PinDataRangePointersStream[] =
    { (PKSDATARANGE)&PinDataRangesStream[0] };

// Capture (DMIC) pin range PINNED to 48 kHz, mono, 16-bit. The DMIC clock is locked
// to 48 kHz and there is no sample-rate/channel conversion in the pipeline, so the
// host must run at 48 kHz / 1 ch. Bit depth is 16-bit: the SOF host copier converts
// the pipeline's internal s32le down to the host's s16le (matching the board topology,
// where the DMIC DAI is s32le but the host comp is s16le). 32-bit host format breaks
// the audio engine's shared-mode GetMixFormat; 16-bit is what it expects for capture.
// Separate from the render range so the speaker keeps its broad format support.
static KSDATARANGE_AUDIO CaptureDataRangesStream[] =
{
    {
        {
            sizeof(KSDATARANGE_AUDIO), 0, 0, 0,
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
            STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
        },
        2,                  // MaximumChannels: present 2ch to Windows (shared-mode engine
                            // refuses a 4ch mic). The DSP captures 4ch internally and the
                            // driver reduces 4ch->2ch into the WaveRT buffer (see sst_dsp).
        16,                 // MinimumBitsPerSample
        16,                 // MaximumBitsPerSample
        48000,              // MinimumSampleFrequency
        48000               // MaximumSampleFrequency
    }
};
static PKSDATARANGE CaptureDataRangePointersStream[] =
    { (PKSDATARANGE)&CaptureDataRangesStream[0] };

// HDMI pin range PINNED to 48 kHz, stereo, 16-bit: the display link runs 48 kHz and the HDMI
// pipeline has no sample-rate converter; the DSP's volume stage widens 16-bit to the link's
// 32-bit container. The engine resamples/downmixes anything else in shared mode.
static KSDATARANGE_AUDIO HdmiDataRangesStream[] =
{
    {
        {
            sizeof(KSDATARANGE_AUDIO), 0, 0, 0,
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
            STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
        },
        2,                  // MaximumChannels
        16,                 // MinimumBitsPerSample
        16,                 // MaximumBitsPerSample
        48000,              // MinimumSampleFrequency
        48000               // MaximumSampleFrequency
    }
};
static PKSDATARANGE HdmiDataRangePointersStream[] =
    { (PKSDATARANGE)&HdmiDataRangesStream[0] };

static KSDATARANGE PinDataRangesBridge[] =
{
    {
        sizeof(KSDATARANGE), 0, 0, 0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
    }
};
static PKSDATARANGE PinDataRangePointersBridge[] =
    { &PinDataRangesBridge[0] };

// ---- render filter: host(IN) -> bridge(OUT) -------------------------------
static PCPIN_DESCRIPTOR WaveRenderPins[] =
{
    // KSPIN_WAVE_RENDER_HOST
    { 1, 1, 0, NULL,
      { 0, NULL, 0, NULL,
        SIZEOF_ARRAY(PinDataRangePointersStream), PinDataRangePointersStream,
        KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_SINK, &KSCATEGORY_AUDIO, NULL, 0 } },
    // KSPIN_WAVE_RENDER_BRIDGE
    { 0, 0, 0, NULL,
      { 0, NULL, 0, NULL,
        SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, NULL, NULL, 0 } }
};
static PCCONNECTION_DESCRIPTOR WaveRenderConnections[] =
{
    { PCFILTER_NODE, KSPIN_WAVE_RENDER_HOST, PCFILTER_NODE, KSPIN_WAVE_RENDER_BRIDGE }
};
static const GUID WaveRenderCategories[] =
{
    STATICGUIDOF(KSCATEGORY_AUDIO),
    STATICGUIDOF(KSCATEGORY_RENDER),
    STATICGUIDOF(KSCATEGORY_REALTIME)
};
const PCFILTER_DESCRIPTOR WaveRenderFilter =
{
    0, NULL, sizeof(PCPIN_DESCRIPTOR),
    SIZEOF_ARRAY(WaveRenderPins), WaveRenderPins,
    sizeof(PCNODE_DESCRIPTOR), 0, NULL,
    SIZEOF_ARRAY(WaveRenderConnections), WaveRenderConnections,
    SIZEOF_ARRAY(WaveRenderCategories), WaveRenderCategories
};

// ---- HDMI render filter: same shape, 48 kHz / 2ch / 16-bit host pin --------
static PCPIN_DESCRIPTOR WaveHdmiPins[] =
{
    // KSPIN_WAVE_RENDER_HOST
    { 1, 1, 0, NULL,
      { 0, NULL, 0, NULL,
        SIZEOF_ARRAY(HdmiDataRangePointersStream), HdmiDataRangePointersStream,
        KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_SINK, &KSCATEGORY_AUDIO, NULL, 0 } },
    // KSPIN_WAVE_RENDER_BRIDGE
    { 0, 0, 0, NULL,
      { 0, NULL, 0, NULL,
        SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, NULL, NULL, 0 } }
};
const PCFILTER_DESCRIPTOR WaveHdmiFilter =
{
    0, NULL, sizeof(PCPIN_DESCRIPTOR),
    SIZEOF_ARRAY(WaveHdmiPins), WaveHdmiPins,
    sizeof(PCNODE_DESCRIPTOR), 0, NULL,
    SIZEOF_ARRAY(WaveRenderConnections), WaveRenderConnections,
    SIZEOF_ARRAY(WaveRenderCategories), WaveRenderCategories
};

// ---- capture filter: bridge(IN) -> host(OUT) ------------------------------
static PCPIN_DESCRIPTOR WaveCapturePins[] =
{
    // KSPIN_WAVE_CAPTURE_BRIDGE
    { 0, 0, 0, NULL,
      { 0, NULL, 0, NULL,
        SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE, NULL, NULL, 0 } },
    // KSPIN_WAVE_CAPTURE_HOST
    { 1, 1, 0, NULL,
      { 0, NULL, 0, NULL,
        SIZEOF_ARRAY(CaptureDataRangePointersStream), CaptureDataRangePointersStream,
        KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_SINK, &KSCATEGORY_AUDIO, NULL, 0 } }
};
static PCCONNECTION_DESCRIPTOR WaveCaptureConnections[] =
{
    { PCFILTER_NODE, KSPIN_WAVE_CAPTURE_BRIDGE, PCFILTER_NODE, KSPIN_WAVE_CAPTURE_HOST }
};
static const GUID WaveCaptureCategories[] =
{
    STATICGUIDOF(KSCATEGORY_AUDIO),
    STATICGUIDOF(KSCATEGORY_CAPTURE),
    STATICGUIDOF(KSCATEGORY_REALTIME)
};
const PCFILTER_DESCRIPTOR WaveCaptureFilter =
{
    0, NULL, sizeof(PCPIN_DESCRIPTOR),
    SIZEOF_ARRAY(WaveCapturePins), WaveCapturePins,
    sizeof(PCNODE_DESCRIPTOR), 0, NULL,
    SIZEOF_ARRAY(WaveCaptureConnections), WaveCaptureConnections,
    SIZEOF_ARRAY(WaveCaptureCategories), WaveCaptureCategories
};

//============================================================================
// CMiniportWaveRT
//============================================================================
CMiniportWaveRT::~CMiniportWaveRT()
{
    PAGED_CODE();
    if (m_pPort) { m_pPort->Release(); m_pPort = nullptr; }
}

STDMETHODIMP
CMiniportWaveRT::NonDelegatingQueryInterface(_In_ REFIID Interface, _COM_Outptr_ PVOID* Object)
{
    PAGED_CODE();
    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = (PVOID)(PUNKNOWN)(PMINIPORTWAVERT)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniport)) {
        *Object = (PVOID)(PMINIPORT)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRT)) {
        *Object = (PVOID)(PMINIPORTWAVERT)this;
    } else {
        *Object = NULL;
    }
    if (*Object) { ((PUNKNOWN)*Object)->AddRef(); return STATUS_SUCCESS; }
    return STATUS_INVALID_PARAMETER;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::GetDescription(_Out_ PPCFILTER_DESCRIPTOR* Description)
{
    PAGED_CODE();
    ASSERT(Description && m_pEndpoint);
    *Description = (PPCFILTER_DESCRIPTOR)m_pEndpoint->WaveFilter;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::DataRangeIntersection(_In_ ULONG PinId, _In_ PKSDATARANGE DataRange,
    _In_ PKSDATARANGE MatchingDataRange, _In_ ULONG OutputBufferLength,
    _Out_opt_ PVOID ResultantFormat, _Out_ PULONG ResultantFormatLength)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(PinId);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(MatchingDataRange);

    // Force the DMIC mic-array capture pin to EXACTLY 48 kHz / 2ch / 16-bit. The SOF DMIC
    // DAI runs 4-channel (2 PDM controllers), but the Windows shared-mode engine refuses a
    // 4ch mic (GetMixFormat/Activate fail), so we present 2ch here and the driver reduces
    // the DSP's 4ch capture to 2ch in the capture copy path (CsSstDspCaptureStart + the
    // stream timer DPC). PortCls' default intersection would otherwise let the engine open
    // mono, which the DSP capture trigger mismatches. Other endpoints use the default.
    if (!m_pEndpoint || m_pEndpoint->TopoFilter != &TopoMicArrayFilter) {
        *ResultantFormatLength = 0;
        return STATUS_NOT_IMPLEMENTED;
    }

    ULONG reqSize = sizeof(KSDATAFORMAT_WAVEFORMATEX);
    if (OutputBufferLength == 0) { *ResultantFormatLength = reqSize; return STATUS_BUFFER_OVERFLOW; }
    if (OutputBufferLength < reqSize) { *ResultantFormatLength = 0; return STATUS_BUFFER_TOO_SMALL; }
    if (!ResultantFormat) { *ResultantFormatLength = 0; return STATUS_INVALID_PARAMETER; }

    PKSDATAFORMAT_WAVEFORMATEX wfx = (PKSDATAFORMAT_WAVEFORMATEX)ResultantFormat;
    RtlZeroMemory(wfx, reqSize);
    wfx->DataFormat.FormatSize = reqSize;
    wfx->DataFormat.MajorFormat = CaptureDataRangesStream[0].DataRange.MajorFormat;
    wfx->DataFormat.SubFormat   = CaptureDataRangesStream[0].DataRange.SubFormat;
    wfx->DataFormat.Specifier   = CaptureDataRangesStream[0].DataRange.Specifier;
    wfx->DataFormat.SampleSize  = 4;                 // 2ch * 16-bit
    wfx->WaveFormatEx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx->WaveFormatEx.nChannels       = 2;
    wfx->WaveFormatEx.nSamplesPerSec  = 48000;
    wfx->WaveFormatEx.nBlockAlign     = 4;
    wfx->WaveFormatEx.nAvgBytesPerSec = 48000 * 4;
    wfx->WaveFormatEx.wBitsPerSample  = 16;
    wfx->WaveFormatEx.cbSize          = 0;
    *ResultantFormatLength = reqSize;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::Init(_In_ PUNKNOWN UnknownAdapter, _In_ PRESOURCELIST, _In_ PPORTWAVERT Port)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(UnknownAdapter);
    m_pPort = Port;
    m_pPort->AddRef();
    DBGPRINT("WaveRT miniport Init");
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::NewStream(_Out_ PMINIPORTWAVERTSTREAM* OutStream,
    _In_ PPORTWAVERTSTREAM PortStream, _In_ ULONG Pin, _In_ BOOLEAN Capture,
    _In_ PKSDATAFORMAT DataFormat)
{
    CsSstPwrNote(CSSST_PWRNOTE_NEWSTREAM);
    PAGED_CODE();
    *OutStream = NULL;

    PCMiniportWaveRTStream stream =
        new (NonPagedPoolNx, CSSST_POOLTAG) CMiniportWaveRTStream(NULL);
    if (!stream) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    stream->AddRef();

    NTSTATUS status = stream->Init(this, PortStream, Pin, Capture, DataFormat);
    if (!NT_SUCCESS(status)) {
        stream->Release();
        return status;
    }

    *OutStream = (PMINIPORTWAVERTSTREAM)(PMINIPORTWAVERTSTREAMNOTIFICATION)stream;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION Desc)
{
    PAGED_CODE();
    RtlZeroMemory(Desc, sizeof(*Desc));
    Desc->Master           = TRUE;
    Desc->ScatterGather    = TRUE;
    Desc->Dma32BitAddresses= TRUE;
    Desc->InterfaceType    = PCIBus;
    Desc->MaximumLength    = 0xFFFFFFFF;
    return STATUS_SUCCESS;
}

NTSTATUS
CreateMiniportWaveRT(_Out_ PUNKNOWN* Unknown, _In_opt_ PUNKNOWN UnknownOuter, _In_ POOL_TYPE,
    _In_ PCSSST_ENDPOINT Endpoint)
{
    PAGED_CODE();
    PCMiniportWaveRT obj = new (NonPagedPoolNx, CSSST_POOLTAG) CMiniportWaveRT(UnknownOuter);
    if (!obj) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    obj->SetEndpoint(Endpoint);
    *Unknown = (PUNKNOWN)(PMINIPORTWAVERT)obj;
    (*Unknown)->AddRef();
    return STATUS_SUCCESS;
}

//============================================================================
// CMiniportWaveRTStream
//============================================================================
CMiniportWaveRTStream::~CMiniportWaveRTStream()
{
    StopTimer();
    PCSSST_ADAPTER adapter = CsSstGetAdapter();
    PCSSST_DSP dsp = (adapter && adapter->Dsp) ? (PCSSST_DSP)adapter->Dsp : nullptr;
    if (m_bCapture && dsp) {
        KeWaitForSingleObject(&dsp->CapLock, Executive, KernelMode, FALSE, NULL);
        if (dsp->CapturePending == this) { dsp->CapturePending = nullptr; }
        if (m_bDspStream) { StopDspCapture(dsp); }
        KeReleaseMutex(&dsp->CapLock, FALSE);
    } else if (m_bDspStream && dsp) {
        StopDspRender(dsp);
    }
    m_bDspStream = FALSE;
    if (m_pMdl && m_pPortStream) {
        m_pPortStream->FreePagesFromMdl(m_pMdl);
    }
    m_pMdl = nullptr;
    m_pBuffer = nullptr;
    if (m_pPortStream) { m_pPortStream->Release(); m_pPortStream = nullptr; }
}

STDMETHODIMP
CMiniportWaveRTStream::NonDelegatingQueryInterface(_In_ REFIID Interface, _COM_Outptr_ PVOID* Object)
{
    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = (PVOID)(PUNKNOWN)(PMINIPORTWAVERTSTREAM)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTStream)) {
        *Object = (PVOID)(PMINIPORTWAVERTSTREAM)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTStreamNotification)) {
        *Object = (PVOID)(PMINIPORTWAVERTSTREAMNOTIFICATION)this;
    } else {
        *Object = NULL;
    }
    if (*Object) { ((PUNKNOWN)*Object)->AddRef(); return STATUS_SUCCESS; }
    return STATUS_INVALID_PARAMETER;
}

NTSTATUS
CMiniportWaveRTStream::Init(_In_ CMiniportWaveRT* Miniport, _In_ PPORTWAVERTSTREAM PortStream,
    _In_ ULONG Pin, _In_ BOOLEAN Capture, _In_ PKSDATAFORMAT DataFormat)
{
    m_pMiniport   = Miniport;
    m_pPortStream = PortStream;
    m_pPortStream->AddRef();
    m_ulPin       = Pin;
    m_bCapture    = Capture;
    m_bHdmi       = (Miniport->GetEndpoint() && Miniport->GetEndpoint()->Hdmi);
    m_State       = KSSTATE_STOP;

    KeInitializeSpinLock(&m_EventLock);
    KeInitializeDpc(&m_Dpc, (PKDEFERRED_ROUTINE)CMiniportWaveRTStream::TimerDpc, this);
    KeInitializeTimer(&m_Timer);

    NTSTATUS status = SetFormat(DataFormat);
    return status;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::SetFormat(_In_ PKSDATAFORMAT DataFormat)
{
    if (!IsEqualGUIDAligned(DataFormat->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
        !IsEqualGUIDAligned(DataFormat->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)) {
        return STATUS_INVALID_PARAMETER;
    }
    PWAVEFORMATEX wfx = &((PKSDATAFORMAT_WAVEFORMATEX)DataFormat)->WaveFormatEx;
    m_ulByteRate = wfx->nAvgBytesPerSec;
    if (m_ulByteRate == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    m_ulRate     = wfx->nSamplesPerSec;
    m_usChannels = wfx->nChannels;
    m_usBits     = wfx->wBitsPerSample;
    return STATUS_SUCCESS;
}

NTSTATUS
CMiniportWaveRTStream::AllocateBufferCommon(ULONG RequestedSize, PMDL* Mdl, ULONG* ActualSize,
    ULONG* OffsetFromFirstPage, MEMORY_CACHING_TYPE* CacheType)
{
    PHYSICAL_ADDRESS high;
    // SOF IPC3 page tables encode 20-bit page frame numbers for render DMA.
    high.QuadPart = m_bCapture ? -1 : 0xFFFFFFFFLL;

    PMDL mdl = m_pPortStream->AllocatePagesForMdl(high, RequestedSize);
    if (!mdl) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (MmGetMdlByteCount(mdl) < RequestedSize || MmGetMdlByteOffset(mdl) != 0) {
        m_pPortStream->FreePagesFromMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PVOID va = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    if (!va) {
        m_pPortStream->FreePagesFromMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(va, RequestedSize);

    m_pMdl         = mdl;
    m_pBuffer      = (PBYTE)va;
    m_ulBufferSize = RequestedSize;

    *Mdl                 = mdl;
    *ActualSize          = RequestedSize;
    *OffsetFromFirstPage = 0;
    *CacheType           = MmCached;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::AllocateAudioBuffer(_In_ ULONG RequestedSize, _Out_ PMDL* Mdl,
    _Out_ ULONG* ActualSize, _Out_ ULONG* OffsetFromFirstPage, _Out_ MEMORY_CACHING_TYPE* CacheType)
{
    m_ulNotifyCount = 0;
    m_ulNotifyBytes = 0;
    return AllocateBufferCommon(RequestedSize, Mdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::AllocateBufferWithNotification(_In_ ULONG NotificationCount,
    _In_ ULONG RequestedSize, _Out_ PMDL* Mdl, _Out_ ULONG* ActualSize,
    _Out_ ULONG* OffsetFromFirstPage, _Out_ MEMORY_CACHING_TYPE* CacheType)
{
    if (NotificationCount == 0 || RequestedSize == 0 ||
        (RequestedSize % NotificationCount) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    m_ulNotifyCount = NotificationCount;
    m_ulNotifyBytes = RequestedSize / NotificationCount;
    return AllocateBufferCommon(RequestedSize, Mdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID)
CMiniportWaveRTStream::FreeAudioBuffer(_In_opt_ PMDL Mdl, _In_ ULONG)
{
    StopTimer();
    if (Mdl && m_pPortStream) {
        m_pPortStream->FreePagesFromMdl(Mdl);
    }
    m_pMdl = nullptr;
    m_pBuffer = nullptr;
    m_ulBufferSize = 0;
}

STDMETHODIMP_(VOID)
CMiniportWaveRTStream::FreeBufferWithNotification(_In_opt_ PMDL Mdl, _In_ ULONG Size)
{
    FreeAudioBuffer(Mdl, Size);
    m_ulNotifyCount = 0;
    m_ulNotifyBytes = 0;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::RegisterNotificationEvent(_In_ PKEVENT Event)
{
    KIRQL irql;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    KeAcquireSpinLock(&m_EventLock, &irql);
    for (ULONG i = 0; i < MAX_NOTIFICATION_EVENTS; i++) {
        if (m_Events[i] == nullptr) { m_Events[i] = Event; status = STATUS_SUCCESS; break; }
    }
    KeReleaseSpinLock(&m_EventLock, irql);
    return status;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::UnregisterNotificationEvent(_In_ PKEVENT Event)
{
    KIRQL irql;
    KeAcquireSpinLock(&m_EventLock, &irql);
    for (ULONG i = 0; i < MAX_NOTIFICATION_EVENTS; i++) {
        if (m_Events[i] == Event) { m_Events[i] = nullptr; }
    }
    KeReleaseSpinLock(&m_EventLock, irql);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::GetPosition(_Out_ PKSAUDIO_POSITION Position)
{
    // DSP playback: report the REAL output-DMA position (host LPIB), not a free-running
    // wall-clock estimate. The estimate drifts from the DSP's actual consumption, so the
    // engine writes over data the DSP has not read yet -> intermittent garbled playback.
    // The host output LPIB is reliable (it is also the playback liveness signal).
    if (m_bDspStream && !m_bCapture && m_State == KSSTATE_RUN && m_ulBufferSize) {
        PCSSST_ADAPTER adapter = CsSstGetAdapter();
        PCSSST_DSP dsp = adapter ? (PCSSST_DSP)adapter->Dsp : nullptr;
        if (dsp) {
            ULONG lpib = (m_bHdmi ? CsSstDspHdmiLpib(dsp) : CsSstDspPlaybackLpib(dsp)) % m_ulBufferSize;
            Position->PlayOffset  = lpib;
            Position->WriteOffset = (lpib + m_ulNotifyBytes) % m_ulBufferSize;
            return STATUS_SUCCESS;
        }
    }

    // For the DSP mic-array capture, m_ullPlayBytes is advanced from the real input-DMA
    // position by the timer DPC (CsSstDspCaptureReduce); don't overwrite it with the
    // free-running time estimate. The silent Layer-A paths stay time-based.
    if (!(m_bCapture && m_bDspStream) &&
        m_State == KSSTATE_RUN && m_ulByteRate && m_ulBufferSize) {
        ULONGLONG now     = KeQueryInterruptTime();
        ULONGLONG elapsed = now - m_ullStart100ns;                  // 100ns units
        m_ullPlayBytes    = (elapsed * m_ulByteRate) / 10000000ULL; // bytes consumed
    }
    if (m_ulBufferSize) {
        Position->PlayOffset  = m_ullPlayBytes % m_ulBufferSize;
        Position->WriteOffset = (m_ullPlayBytes + m_ulNotifyBytes) % m_ulBufferSize;
    } else {
        Position->PlayOffset = 0;
        Position->WriteOffset = 0;
    }
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID)
CMiniportWaveRTStream::GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY* Latency)
{
    // No real hardware FIFO/codec delay in the silent path.
    RtlZeroMemory(Latency, sizeof(*Latency));
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER* Register)
{
    // No mapped hardware position register; port falls back to polling GetPosition().
    RtlZeroMemory(Register, sizeof(*Register));
    return STATUS_NOT_IMPLEMENTED;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER* Register)
{
    RtlZeroMemory(Register, sizeof(*Register));
    return STATUS_NOT_IMPLEMENTED;
}

// Stop this render stream's DSP route (the HDMI pipeline, or the speaker/headphone one).
// PASSIVE_LEVEL.
VOID
CMiniportWaveRTStream::StopDspRender(_In_ PCSSST_DSP Dsp)
{
    if (m_bHdmi) { CsSstDspHdmiStop(Dsp); } else { CsSstDspStreamStop(Dsp); }
}

// Set the stream the DSP capture feeds. Taken under CapDataLock so the timer DPC never
// copies into a stream that no longer owns the capture (or from buffers being freed).
VOID
CMiniportWaveRTStream::SetCaptureOwner(_In_ PCSSST_DSP Dsp, _In_opt_ CMiniportWaveRTStream* Owner)
{
    KIRQL irql;
    KeAcquireSpinLock(&Dsp->CapDataLock, &irql);
    Dsp->CaptureOwner = Owner;
    KeReleaseSpinLock(&Dsp->CapDataLock, irql);
}

// Start this capture stream (DMIC array or headset mic) on the DSP capture pipeline.
// PASSIVE_LEVEL, Dsp->CapLock held, pipeline free.
VOID
CMiniportWaveRTStream::StartDspCapture(_In_ PCSSST_DSP Dsp)
{
    BOOLEAN headsetMic = (m_pMiniport->GetEndpoint()->TopoFilter == &TopoMicJackFilter);
    ULONG period = m_ulNotifyBytes ? m_ulNotifyBytes : (m_ulBufferSize / 2);
    ULONG capfmt[5] = { m_ulRate, m_usChannels, m_usBits, m_ulBufferSize, period };
    CsSstPublishMemDump(L"CapFmt", capfmt, 5);   // rate,ch,bits,bufbytes,period
    NTSTATUS ds = CsSstDspCaptureStart(Dsp, m_pMdl, m_ulBufferSize, period,
                                       m_ulRate, m_usChannels, m_usBits, headsetMic);
    m_bDspStream = NT_SUCCESS(ds);
    if (m_bDspStream) { SetCaptureOwner(Dsp, this); }
    CsSstPublishStreamResult(m_bDspStream ? 1u : 0u,
                             Dsp->CapPcmError, Dsp->CapTrigError,
                             Dsp->CapDaiError, Dsp->DiagCapLpib, Dsp->DiagCapLpibDelta);
    DBGPRINT("WaveRT RUN: DSP capture start 0x%08x (%luHz %uch %ubit)",
             ds, m_ulRate, m_usChannels, m_usBits);
}

// Stop this stream's DSP capture, then start the capture stream that was waiting for the
// pipeline (if it is still running). PASSIVE_LEVEL, Dsp->CapLock held.
VOID
CMiniportWaveRTStream::StopDspCapture(_In_ PCSSST_DSP Dsp)
{
    SetCaptureOwner(Dsp, nullptr);
    CsSstDspCaptureStop(Dsp);
    m_bDspStream = FALSE;
    CMiniportWaveRTStream* next = (CMiniportWaveRTStream*)Dsp->CapturePending;
    Dsp->CapturePending = nullptr;
    if (next && next != this && next->m_State == KSSTATE_RUN && !next->m_bDspStream) {
        next->StartDspCapture(Dsp);
        CsSstPwrEvent(CSSST_PWREV_CAPTURE_HANDOVER, next->m_bDspStream ? 1u : 0u,
                      Dsp->CaptureIsHeadsetMic ? 2u : 1u);
    }
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::SetState(_In_ KSSTATE State)
{
    CsSstPwrNote(CSSST_PWRNOTE_SETSTATE);
    // DSP playback: a render stream drives the real DSP pipeline when it is ready.
    // The periodic timer still runs (WASAPI notifications + position estimate), so
    // if the DSP isn't ready or fails to start we transparently fall back to the
    // validated silent path (Layer A). WaveRT SetState is PASSIVE_LEVEL.
    PCSSST_ADAPTER adapter = CsSstGetAdapter();
    PCSSST_DSP dsp = adapter ? (PCSSST_DSP)adapter->Dsp : nullptr;

    switch (State) {
    case KSSTATE_RUN:
        // Resume so that position continues from m_ullPlayBytes.
        m_ullStart100ns = KeQueryInterruptTime() -
            (m_ullPlayBytes * 10000000ULL / (m_ulByteRate ? m_ulByteRate : 1));
        m_State = KSSTATE_RUN;
        StartTimer();

        // Record why the DSP-start gate did/didn't fire (diagnostics).
        CsSstPublishStreamGate((ULONG)State, m_bDspStream ? 1u : 0u, m_bCapture ? 1u : 0u,
                               m_pMdl ? 1u : 0u, m_ulBufferSize,
                               (dsp && dsp->PlaybackReady) ? 1u : 0u,
                               (dsp && dsp->StreamActive) ? 1u : 0u);
        if (m_bCapture) {
            PCSSST_ENDPOINT ep = (m_pMiniport) ? m_pMiniport->GetEndpoint() : nullptr;
            ULONG cg[4] = {
                (dsp && dsp->CaptureActive) ? 1u : 0u,
                ep ? 1u : 0u,
                (ep && ep->TopoFilter == &TopoMicJackFilter) ? 1u : 0u,
                (ep && ep->TopoFilter == &TopoMicArrayFilter) ? 1u : 0u };
            CsSstPublishMemDump(L"CapGate", cg, 4);   // CaptureActive, hasEp, isMicJack, isMicArray
        }

        // HDMI: its own DSP pipeline, host DMA and link DMA - independent of the speaker /
        // headphone route. No sink (or a DSP still down after resume) leaves the silent path.
        if (m_bHdmi) {
            if (!m_bDspStream && m_pMdl && m_ulBufferSize && dsp &&
                (dsp->PlaybackReady || dsp->ReinitPending)) {
                ULONG period = m_ulNotifyBytes ? m_ulNotifyBytes : (m_ulBufferSize / 2);
                NTSTATUS ds = CsSstDspHdmiStart(dsp, m_pMdl, m_ulBufferSize, period, m_usBits);
                m_bDspStream = NT_SUCCESS(ds);
                ULONG hs[4] = { (ULONG)ds, (ULONG)dsp->DiagHdmiDaiErr, (ULONG)dsp->DiagHdmiPcmErr,
                                (ULONG)dsp->DiagHdmiTrigErr };
                CsSstPublishMemDump(L"HdmiStream", hs, 4);   // status, dai/pcm/trigger errors
                DBGPRINT("WaveRT RUN: HDMI stream start 0x%08x (%luHz %uch %ubit)",
                         ds, m_ulRate, m_usChannels, m_usBits);
            }
        }
        else if (!m_bDspStream && !m_bCapture && m_pMdl && m_ulBufferSize &&
            dsp && (dsp->PlaybackReady || dsp->ReinitPending) && !dsp->StreamActive) {
            ULONG period = m_ulNotifyBytes ? m_ulNotifyBytes : (m_ulBufferSize / 2);
            // Route this render stream by its endpoint: the Headphones endpoint drives the
            // SSP0/RT5682 headset pipeline; the Speaker endpoint drives SSP1.
            BOOLEAN toHeadset = (m_pMiniport && m_pMiniport->GetEndpoint() &&
                                 m_pMiniport->GetEndpoint()->TopoFilter == &TopoHeadphonesFilter);
            NTSTATUS ds = CsSstDspStreamStart(dsp, m_pMdl, m_ulBufferSize, period,
                                              m_ulRate, m_usChannels, m_usBits, toHeadset);
            m_bDspStream = NT_SUCCESS(ds);
            CsSstPublishStreamResult(m_bDspStream ? 1u : 0u,
                                     dsp->StreamPcmError, dsp->StreamTrigError,
                                     dsp->StreamDaiError, dsp->DiagHostPosn, dsp->DiagDaiPosn);
            DBGPRINT("WaveRT RUN: DSP stream start 0x%08x (%luHz %uch %ubit)",
                     ds, m_ulRate, m_usChannels, m_usBits);
        }
        // Capture: the integrated mic-array (DMIC) and the headset mic-jack (RT5682 on
        // SSP0) both drive the DSP capture pipeline; HeadsetMic selects which.
        // There is ONE DSP capture pipeline. When Windows switches input (e.g. Microphone Array
        // -> headset mic after a plug-in) it starts the new stream ~0.5 s BEFORE stopping the
        // old one; a busy pipeline used to drop the new stream for good (silent recording).
        // Now it waits in CapturePending and the owner's stop hands the pipeline over.
        else if (!m_bDspStream && m_bCapture && m_pMdl && m_ulBufferSize &&
                 dsp && (dsp->PlaybackReady || dsp->ReinitPending) &&
                 m_pMiniport && m_pMiniport->GetEndpoint() &&
                 (m_pMiniport->GetEndpoint()->TopoFilter == &TopoMicArrayFilter ||
                  m_pMiniport->GetEndpoint()->TopoFilter == &TopoMicJackFilter)) {
            KeWaitForSingleObject(&dsp->CapLock, Executive, KernelMode, FALSE, NULL);
            if (!dsp->CaptureActive) {
                StartDspCapture(dsp);
            } else if (CsSstDiagReadDword(L"CapPreempt", 1) != 0) {
                // Newest stream wins; the previous owner waits and gets the pipeline back when
                // this one stops. Apps keep a stream open on the default input (e.g. Sound
                // Recorder) while recording from another mic, so waiting alone could be forever.
                CMiniportWaveRTStream* old = (CMiniportWaveRTStream*)dsp->CaptureOwner;
                BOOLEAN oldHeadset = dsp->CaptureIsHeadsetMic;
                SetCaptureOwner(dsp, nullptr);
                CsSstDspCaptureStop(dsp);
                if (old) {
                    old->m_bDspStream = FALSE;
                    dsp->CapturePending = (old->m_State == KSSTATE_RUN) ? old : nullptr;
                }
                StartDspCapture(dsp);
                CsSstPwrEvent(CSSST_PWREV_CAPTURE_PREEMPT,
                              (m_pMiniport->GetEndpoint()->TopoFilter == &TopoMicJackFilter) ? 2u : 1u,
                              oldHeadset ? 2u : 1u);
            } else {
                dsp->CapturePending = this;
                CsSstPwrEvent(CSSST_PWREV_CAPTURE_SKIPPED,
                              (m_pMiniport->GetEndpoint()->TopoFilter == &TopoMicJackFilter) ? 1u : 0u,
                              dsp->CaptureIsHeadsetMic ? 2u : 1u);
            }
            KeReleaseMutex(&dsp->CapLock, FALSE);
        }
        else if (m_bCapture) {
            // Neither DSP branch fired for a capture stream - re-evaluate each condition at
            // the exact decision point to find which one blocks the headset-mic capture.
            PCSSST_ENDPOINT ep = m_pMiniport ? m_pMiniport->GetEndpoint() : nullptr;
            ULONG cm[6] = { m_bDspStream ? 1u : 0u, m_pMdl ? 1u : 0u, m_ulBufferSize,
                            (dsp && dsp->PlaybackReady) ? 1u : 0u,
                            (dsp && dsp->CaptureActive) ? 1u : 0u,
                            (ep && (ep->TopoFilter == &TopoMicJackFilter ||
                                    ep->TopoFilter == &TopoMicArrayFilter)) ? 1u : 0u };
            CsSstPublishMemDump(L"CapMiss", cm, 6);   // dspStream, hasMdl, bufsize, ready, capActive, epMatch
            // Power/stream log: capture RUN not started on the DSP. A = this endpoint is the
            // headset mic; B = a capture is already active (and whether it is the headset mic).
            CsSstPwrEvent(CSSST_PWREV_CAPTURE_SKIPPED,
                          (ep && ep->TopoFilter == &TopoMicJackFilter) ? 1u : 0u,
                          (dsp && dsp->CaptureActive) ? (dsp->CaptureIsHeadsetMic ? 2u : 1u) : 0u);
        }
        break;

    case KSSTATE_PAUSE:
    case KSSTATE_ACQUIRE:
        StopTimer();
        if (m_bCapture && dsp) {
            KeWaitForSingleObject(&dsp->CapLock, Executive, KernelMode, FALSE, NULL);
            if (dsp->CapturePending == this) { dsp->CapturePending = nullptr; }
            if (m_bDspStream) { StopDspCapture(dsp); }
            KeReleaseMutex(&dsp->CapLock, FALSE);
        } else if (m_bDspStream && dsp) {
            StopDspRender(dsp);
            m_bDspStream = FALSE;
        }
        m_State = State;
        break;

    case KSSTATE_STOP:
        StopTimer();
        if (m_bCapture && dsp) {
            KeWaitForSingleObject(&dsp->CapLock, Executive, KernelMode, FALSE, NULL);
            if (dsp->CapturePending == this) { dsp->CapturePending = nullptr; }
            if (m_bDspStream) { StopDspCapture(dsp); }
            KeReleaseMutex(&dsp->CapLock, FALSE);
        } else if (m_bDspStream && dsp) {
            StopDspRender(dsp);
            m_bDspStream = FALSE;
        }
        m_ullPlayBytes = 0;
        m_State = KSSTATE_STOP;
        break;
    }
    return STATUS_SUCCESS;
}

VOID CMiniportWaveRTStream::StartTimer()
{
    // Use the client's notification period, or a 10 ms default when it allocated without
    // notifications (polling clients). The DPC is needed for DMIC capture: it drives the
    // 4ch->2ch reduce into the WaveRT buffer and services the DSP notify channel, so the
    // timer must run even without a client notification period.
    ULONG notifyBytes = m_ulNotifyBytes;
    if (notifyBytes == 0 && m_ulByteRate) { notifyBytes = m_ulByteRate / 100; }  // ~10 ms
    if (notifyBytes && m_ulByteRate) {
        LARGE_INTEGER due;
        LONGLONG period100ns =
            -(LONGLONG)((ULONGLONG)notifyBytes * 10000000ULL / m_ulByteRate);
        due.QuadPart = period100ns;
        LONG periodMs = (LONG)((ULONGLONG)notifyBytes * 1000ULL / m_ulByteRate);
        if (periodMs < 1) { periodMs = 1; }
        KeSetTimerEx(&m_Timer, due, periodMs, &m_Dpc);
    }
}

VOID CMiniportWaveRTStream::StopTimer()
{
    KeCancelTimer(&m_Timer);
}

VOID CMiniportWaveRTStream::OnTimer()
{
    // Pump DSP->host notifications so the firmware's (BUSY-blocked) notification
    // channel stays drained while a DSP stream is running - otherwise the pipeline
    // stalls on the first unacknowledged notification. Runs at DISPATCH_LEVEL.
    if (m_bDspStream) {
        PCSSST_ADAPTER adapter = CsSstGetAdapter();
        if (adapter && adapter->Dsp) {
            PCSSST_DSP dsp = (PCSSST_DSP)adapter->Dsp;
            CsSstSofServiceNotify(dsp);
            // DMIC capture: mix the DSP's private 4ch buffer down to this 2ch WaveRT
            // buffer and advance the capture position by the bytes just produced.
            // Only the capture OWNER copies: another stream may have taken the pipeline over,
            // and ownership is dropped under this lock before its buffers are freed.
            if (m_bCapture && m_pBuffer && m_ulBufferSize) {
                KeAcquireSpinLockAtDpcLevel(&dsp->CapDataLock);
                if (dsp->CaptureOwner == this) {
                    ULONG newBytes = CsSstDspCaptureReduce(dsp, m_pBuffer, m_ulBufferSize);
                    m_ullPlayBytes += newBytes;
                }
                KeReleaseSpinLockFromDpcLevel(&dsp->CapDataLock);
            }
        }
    }

    KeAcquireSpinLockAtDpcLevel(&m_EventLock);
    for (ULONG i = 0; i < MAX_NOTIFICATION_EVENTS; i++) {
        if (m_Events[i]) {
            KeSetEvent(m_Events[i], 0, FALSE);
        }
    }
    KeReleaseSpinLockFromDpcLevel(&m_EventLock);
}

VOID CMiniportWaveRTStream::TimerDpc(_In_ PKDPC, _In_opt_ PVOID Context, _In_opt_ PVOID, _In_opt_ PVOID)
{
    if (Context) {
        ((PCMiniportWaveRTStream)Context)->OnTimer();
    }
}
