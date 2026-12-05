/*++
    mintopo.h - Topology miniport.

    Structure follows Microsoft's SYSVAD audio sample (no sample code is included).
    Describes the render topology: wave-in bridge pin -> Volume -> Mute ->
    physical Speaker pin, with volume/mute property handlers.
--*/
#ifndef _CSSST_MINTOPO_H_
#define _CSSST_MINTOPO_H_

#include "common.h"
#include "adapter.h"
#include "endpoints.h"
#include <stdunk.h>

class CMiniportTopology :
    public IMiniportTopology,
    public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();
    DEFINE_STD_CONSTRUCTOR(CMiniportTopology);
    ~CMiniportTopology();

    VOID SetEndpoint(_In_ PCSSST_ENDPOINT Endpoint) { m_pEndpoint = Endpoint; }
    PCSSST_ENDPOINT GetEndpoint() { return m_pEndpoint; }
    PPORTTOPOLOGY   GetPort()     { return m_pPort; }   // for the jack event handler

    // IMiniport
    STDMETHODIMP_(NTSTATUS) GetDescription(_Out_ PPCFILTER_DESCRIPTOR* Description);
    STDMETHODIMP_(NTSTATUS) DataRangeIntersection(_In_ ULONG PinId,
        _In_ PKSDATARANGE DataRange, _In_ PKSDATARANGE MatchingDataRange,
        _In_ ULONG OutputBufferLength, _Out_opt_ PVOID ResultantFormat,
        _Out_ PULONG ResultantFormatLength);

    // IMiniportTopology
    STDMETHODIMP_(NTSTATUS) Init(_In_ PUNKNOWN UnknownAdapter,
        _In_ PRESOURCELIST ResourceList, _In_ PPORTTOPOLOGY Port);

    // control state (touched by the property handlers)
    LONG m_Volume[CSSST_CHANNELS] = { 0, 0 };   // 1/65536 dB, 0 == 0 dB
    LONG m_Mute[CSSST_CHANNELS]   = { 0, 0 };    // boolean per channel

private:
    PCSSST_ENDPOINT m_pEndpoint = nullptr;
    PPORTTOPOLOGY   m_pPort     = nullptr;
};
typedef CMiniportTopology* PCMiniportTopology;

// property handlers (referenced by the automation tables)
NTSTATUS PropertyHandler_Volume(_In_ PPCPROPERTY_REQUEST Request);
NTSTATUS PropertyHandler_Mute(_In_ PPCPROPERTY_REQUEST Request);
NTSTATUS PropertyHandler_Jack(_In_ PPCPROPERTY_REQUEST Request);
NTSTATUS PropertyHandler_MicArrayGeometry(_In_ PPCPROPERTY_REQUEST Request);

// factory used by the adapter
NTSTATUS CreateMiniportTopology(_Out_ PUNKNOWN* Unknown, _In_opt_ PUNKNOWN UnknownOuter,
    _In_ POOL_TYPE PoolType, _In_ PCSSST_ENDPOINT Endpoint);

#endif // _CSSST_MINTOPO_H_
