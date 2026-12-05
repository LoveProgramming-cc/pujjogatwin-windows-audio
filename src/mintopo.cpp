/*++
    mintopo.cpp - Topology miniport.

    Structure follows Microsoft's SYSVAD audio sample (no sample code is included).
--*/
#include "mintopo.h"
#include "dsp/sst_dsp.h"
#include <ksmedia.h>

//============================================================================
// Push a topology filter's current volume+mute to the DSP:
//   Speaker   -> SOF PGA gain on the playback pipeline (COMP_SET_VALUE).
//   Mic array -> DMIC digital capture gain (scales the reference gain in the reduce).
// No-op for endpoints not routed through the DSP (e.g. the dark RT5682 headset jack):
// they keep a working volume node in the UI with no hardware path to drive.
//============================================================================
static VOID CsSstTopoApplyVolume(_In_ CMiniportTopology* that)
{
    if (!that) { return; }
    PCSSST_ENDPOINT ep = that->GetEndpoint();
    if (!ep) { return; }
    PCSSST_ADAPTER adapter = CsSstGetAdapter();
    PCSSST_DSP dsp = adapter ? (PCSSST_DSP)adapter->Dsp : nullptr;
    if (!dsp) { return; }
    BOOLEAN muted = (that->m_Mute[0] != 0) || (that->m_Mute[1] != 0);
    if (ep->TopoFilter == &TopoSpeakerFilter) {
        (VOID)CsSstDspSetSpeakerVolume(dsp, that->m_Volume, CSSST_CHANNELS, muted);
    } else if (ep->TopoFilter == &TopoHeadphonesFilter) {
        (VOID)CsSstDspSetHeadsetVolume(dsp, that->m_Volume, CSSST_CHANNELS, muted);
    } else if (ep->Hdmi) {
        (VOID)CsSstDspSetHdmiVolume(dsp, that->m_Volume, CSSST_CHANNELS, muted);
    } else if (ep->TopoFilter == &TopoMicArrayFilter || ep->TopoFilter == &TopoMicJackFilter) {
        // One master level per mic endpoint (the channels share it); the capture applies the
        // values of whichever mic is recording.
        CsSstDspSetCaptureVolume(dsp, that->m_Volume[0], muted, ep->TopoFilter == &TopoMicJackFilter);
    }
}

//============================================================================
// Property automation tables
//============================================================================
static PCPROPERTY_ITEM VolumeProperties[] =
{
    {
        &KSPROPSETID_Audio, KSPROPERTY_AUDIO_VOLUMELEVEL,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandler_Volume
    }
};
DEFINE_PCAUTOMATION_TABLE_PROP(AutomationVolume, VolumeProperties);

static PCPROPERTY_ITEM MuteProperties[] =
{
    {
        &KSPROPSETID_Audio, KSPROPERTY_AUDIO_MUTE,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandler_Mute
    }
};
DEFINE_PCAUTOMATION_TABLE_PROP(AutomationMute, MuteProperties);

static PCPROPERTY_ITEM JackProperties[] =
{
    {
        &KSPROPSETID_Jack, KSPROPERTY_JACK_DESCRIPTION,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandler_Jack
    },
    {   // JACK_DESCRIPTION2 advertises presence-detection: with IsConnected=FALSE it lets
        // Windows mark a 3.5mm jack endpoint "not plugged in" (unplugged) rather than active.
        &KSPROPSETID_Jack, KSPROPERTY_JACK_DESCRIPTION2,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandler_Jack
    }
};
// Jack-change event: lets Windows subscribe to KSEVENTSETID_PinCapsChange /
// JACKINFOCHANGE on the 3.5mm jack. The watcher thread fires it (via
// IPortEvents::GenerateEventList) when the plug state changes, so the audio engine
// re-queries presence and auto-switches the default device. PortClass maintains the
// subscription list; the handler only needs to acknowledge add/support/remove.
// Jack event callback. CRITICAL - MUST be DISPATCH_LEVEL-safe: PortCls/KS calls it for ADD
// (subscribe, PASSIVE) but ALSO for REMOVE during filter close via KsFreeEventList, which
// runs at DISPATCH_LEVEL holding the KS event-list spinlock. So NO PAGED_CODE(), no paged
// pool, no registry I/O here. (A PAGED_CODE() + a registry-writing diagnostic here asserted
// at DISPATCH on every jack-filter close -> bugcheck 0x3B / 0xC0000420, crashing the box
// whenever an app closed the Headphones/Mic handle. Found via !analyze of the minidump.)
// On ADD, register the entry on this filter's port event list so the watcher's
// GenerateEventList fires it (PortCls does not auto-add - SYSVAD's model). ADD is PASSIVE, so
// the QueryInterface is safe there; REMOVE just returns without touching anything.
static NTSTATUS CsSstJackEventHandler(_In_ PPCEVENT_REQUEST EventRequest)
{
    if (EventRequest && EventRequest->Verb == PCEVENT_VERB_ADD && EventRequest->MajorTarget) {
        CMiniportTopology* mp = (CMiniportTopology*)(PMINIPORTTOPOLOGY)EventRequest->MajorTarget;
        PPORTTOPOLOGY port = mp ? mp->GetPort() : nullptr;
        if (port) {
            PPORTEVENTS pe = nullptr;
            if (NT_SUCCESS(port->QueryInterface(IID_IPortEvents, (PVOID*)&pe)) && pe) {
                pe->AddEventToEventList(EventRequest->EventEntry);
                pe->Release();
            }
            // HDMI: the presence watcher may have announced the sink before this subscriber
            // existed (at boot the codec is up before the audio service subscribes), so have
            // it announce the current state again on its next poll.
            PCSSST_ADAPTER adapter = CsSstGetAdapter();
            if (adapter && mp->GetEndpoint() && mp->GetEndpoint()->Hdmi) {
                InterlockedExchange(&adapter->HdmiReannounce, 1);
            }
        }
    }
    return STATUS_SUCCESS;
}

static PCEVENT_ITEM JackEvents[] =
{
    {
        &KSEVENTSETID_PinCapsChange,
        KSEVENT_PINCAPS_JACKINFOCHANGE,
        KSEVENT_TYPE_ENABLE | KSEVENT_TYPE_BASICSUPPORT,
        CsSstJackEventHandler
    }
};

// Jack automation table carrying both the properties and the jack-change event.
// Use the WDK macro (its field order is ItemSize, Count, Pointer - hand-rolling it the
// other way around is what crashed portcls.sys with 0x7E).
DEFINE_PCAUTOMATION_TABLE_PROP_EVENT(AutomationJack, JackProperties, JackEvents);

// HDMI jack: the same properties + event. No KSPROPERTY_JACK_SINK_INFO: Windows treats a
// changed sink (name/port id) as a different endpoint, so one first enumerated without a TV
// ("Digital Output") stayed "not present" after the TV arrived; without sink info the
// endpoint keeps one identity and follows presence like the headphone jack.
static PCPROPERTY_ITEM HdmiJackProperties[] =
{
    {
        &KSPROPSETID_Jack, KSPROPERTY_JACK_DESCRIPTION,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandler_Jack
    },
    {
        &KSPROPSETID_Jack, KSPROPERTY_JACK_DESCRIPTION2,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandler_Jack
    }
};
DEFINE_PCAUTOMATION_TABLE_PROP_EVENT(AutomationHdmiJack, HdmiJackProperties, JackEvents);

// Mic-array pin: jack description + mic-array geometry (the geometry lets the audio
// engine open the array at its native channel count instead of defaulting to mono).
static PCPROPERTY_ITEM MicArrayProperties[] =
{
    {
        &KSPROPSETID_Jack, KSPROPERTY_JACK_DESCRIPTION,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandler_Jack
    },
    {
        &KSPROPSETID_Audio, KSPROPERTY_AUDIO_MIC_ARRAY_GEOMETRY,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandler_MicArrayGeometry
    }
};
DEFINE_PCAUTOMATION_TABLE_PROP(AutomationMicArray, MicArrayProperties);

//============================================================================
// Filter descriptors (one per endpoint; they share nodes/connections)
//============================================================================
static KSDATARANGE PinDataRangesBridge[] =
{
    {
        sizeof(KSDATARANGE), 0, 0, 0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
    }
};
static PKSDATARANGE PinDataRangePointersBridge[] = { &PinDataRangesBridge[0] };

// shared nodes: Volume -> Mute
static PCNODE_DESCRIPTOR TopoNodes[] =
{
    { 0, &AutomationVolume, &KSNODETYPE_VOLUME, &KSAUDFNAME_WAVE_VOLUME },
    { 0, &AutomationMute,   &KSNODETYPE_MUTE,   &KSAUDFNAME_WAVE_MUTE   }
};

static const GUID TopoCategories[] =
{
    STATICGUIDOF(KSCATEGORY_AUDIO),
    STATICGUIDOF(KSCATEGORY_TOPOLOGY)
};

// render: bridge(in) -> Volume -> Mute -> phys(out)
static PCCONNECTION_DESCRIPTOR TopoRenderConnections[] =
{
    { PCFILTER_NODE,      KSPIN_TOPO_R_BRIDGE,     KSNODE_TOPO_VOLUME, KSNODEPIN_STANDARD_IN  },
    { KSNODE_TOPO_VOLUME, KSNODEPIN_STANDARD_OUT,  KSNODE_TOPO_MUTE,   KSNODEPIN_STANDARD_IN  },
    { KSNODE_TOPO_MUTE,   KSNODEPIN_STANDARD_OUT,  PCFILTER_NODE,      KSPIN_TOPO_R_PHYS      }
};

// capture: phys(in) -> Volume -> Mute -> bridge(out)
static PCCONNECTION_DESCRIPTOR TopoCaptureConnections[] =
{
    { PCFILTER_NODE,      KSPIN_TOPO_C_PHYS,       KSNODE_TOPO_VOLUME, KSNODEPIN_STANDARD_IN  },
    { KSNODE_TOPO_VOLUME, KSNODEPIN_STANDARD_OUT,  KSNODE_TOPO_MUTE,   KSNODEPIN_STANDARD_IN  },
    { KSNODE_TOPO_MUTE,   KSNODEPIN_STANDARD_OUT,  PCFILTER_NODE,      KSPIN_TOPO_C_BRIDGE    }
};

// --- render pin arrays (bridge IN @0, physical OUT @1 with jack) ------------
static PCPIN_DESCRIPTOR SpeakerPins[] =
{
    { 0,0,0, NULL,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, NULL, 0 } },
    { 0,0,0, &AutomationJack,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, &KSNODETYPE_SPEAKER, NULL, 0 } }
};
static PCPIN_DESCRIPTOR HeadphonesPins[] =
{
    { 0,0,0, NULL,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, NULL, 0 } },
    { 0,0,0, &AutomationJack,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, &KSNODETYPE_HEADPHONES, NULL, 0 } }
};
static PCPIN_DESCRIPTOR HdmiPins[] =
{
    { 0,0,0, NULL,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, NULL, 0 } },
    { 0,0,0, &AutomationHdmiJack,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, &KSNODETYPE_HDMI_INTERFACE, NULL, 0 } }
};

// --- capture pin arrays (physical IN @0 with jack, bridge OUT @1) -----------
static PCPIN_DESCRIPTOR MicArrayPins[] =
{
    // Internal mic presented as a 2-mic MICROPHONE_ARRAY with geometry so the audio
    // engine opens it at its native 2 channels (matching the SOF DMIC's fixed 2ch) and
    // downmixes to mono for apps. The geometry property (AutomationMicArray) is what
    // makes GetMixFormat succeed for an array endpoint.
    { 0,0,0, &AutomationMicArray,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE, &KSNODETYPE_MICROPHONE_ARRAY, NULL, 0 } },
    { 0,0,0, NULL,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, NULL, 0 } }
};
static PCPIN_DESCRIPTOR MicJackPins[] =
{
    { 0,0,0, &AutomationJack,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_IN, KSPIN_COMMUNICATION_NONE, &KSNODETYPE_MICROPHONE, NULL, 0 } },
    { 0,0,0, NULL,
      { 0,NULL,0,NULL, SIZEOF_ARRAY(PinDataRangePointersBridge), PinDataRangePointersBridge,
        KSPIN_DATAFLOW_OUT, KSPIN_COMMUNICATION_NONE, &KSCATEGORY_AUDIO, NULL, 0 } }
};

// 2nd field is the FILTER-level automation table. Windows queries KSPROPERTY_JACK_DESCRIPTION
// as a FILTER property (pin id in Instance) and subscribes to KSEVENT_PINCAPS_JACKINFOCHANGE
// on this same filter table - NOT on the pin. So the 3.5mm jack filters (Headphones, MicJack)
// carry &AutomationJack (jack props + the change event) here; integrated ones stay NULL.
#define TOPO_FILTER_AT(pins, conns, at) \
    { 0, at, sizeof(PCPIN_DESCRIPTOR), SIZEOF_ARRAY(pins), pins, \
      sizeof(PCNODE_DESCRIPTOR), SIZEOF_ARRAY(TopoNodes), TopoNodes, \
      SIZEOF_ARRAY(conns), conns, SIZEOF_ARRAY(TopoCategories), TopoCategories }
#define TOPO_FILTER(pins, conns) TOPO_FILTER_AT(pins, conns, NULL)

#ifdef CSSST_BUILD_PUJ
// Windows mixes shared-mode endpoint volume into PCM. Rapid slider changes
// must not issue live SOF gain transactions on the speaker stream.
static PCCONNECTION_DESCRIPTOR PujSpeakerConnections[] = {
    { PCFILTER_NODE, KSPIN_TOPO_R_BRIDGE, PCFILTER_NODE, KSPIN_TOPO_R_PHYS }
};
const PCFILTER_DESCRIPTOR TopoSpeakerFilter = {
    0, nullptr, sizeof(PCPIN_DESCRIPTOR), SIZEOF_ARRAY(SpeakerPins), SpeakerPins,
    sizeof(PCNODE_DESCRIPTOR), 0, nullptr, SIZEOF_ARRAY(PujSpeakerConnections),
    PujSpeakerConnections, SIZEOF_ARRAY(TopoCategories), TopoCategories
};
#else
const PCFILTER_DESCRIPTOR TopoSpeakerFilter    = TOPO_FILTER(SpeakerPins,    TopoRenderConnections);
#endif
const PCFILTER_DESCRIPTOR TopoHeadphonesFilter = TOPO_FILTER_AT(HeadphonesPins, TopoRenderConnections, &AutomationJack);
const PCFILTER_DESCRIPTOR TopoMicArrayFilter   = TOPO_FILTER(MicArrayPins,   TopoCaptureConnections);
const PCFILTER_DESCRIPTOR TopoMicJackFilter    = TOPO_FILTER_AT(MicJackPins,    TopoCaptureConnections, &AutomationJack);
const PCFILTER_DESCRIPTOR TopoHdmiFilter       = TOPO_FILTER_AT(HdmiPins,       TopoRenderConnections, &AutomationHdmiJack);

//============================================================================
// CMiniportTopology
//============================================================================
CMiniportTopology::~CMiniportTopology()
{
    PAGED_CODE();
    // Drop the jack-event port references (the watcher thread is already stopped by
    // CsSstTeardown before PortClass destroys this miniport).
    if (m_pEndpoint) {
        PCSSST_ADAPTER adapter = CsSstGetAdapter();
        if (adapter && m_pEndpoint->TopoFilter == &TopoHeadphonesFilter && adapter->HpPortEvents) {
            ((PPORTEVENTS)adapter->HpPortEvents)->Release();
            adapter->HpPortEvents = nullptr;
        }
        if (adapter && m_pEndpoint->TopoFilter == &TopoMicJackFilter && adapter->McPortEvents) {
            ((PPORTEVENTS)adapter->McPortEvents)->Release();
            adapter->McPortEvents = nullptr;
        }
        if (adapter && m_pEndpoint->Hdmi && adapter->HdmiPortEvents) {
            ((PPORTEVENTS)adapter->HdmiPortEvents)->Release();
            adapter->HdmiPortEvents = nullptr;
        }
    }
    if (m_pPort) { m_pPort->Release(); m_pPort = nullptr; }
}

STDMETHODIMP
CMiniportTopology::NonDelegatingQueryInterface(_In_ REFIID Interface, _COM_Outptr_ PVOID* Object)
{
    PAGED_CODE();
    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = (PVOID)(PUNKNOWN)(PMINIPORTTOPOLOGY)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniport)) {
        *Object = (PVOID)(PMINIPORT)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportTopology)) {
        *Object = (PVOID)(PMINIPORTTOPOLOGY)this;
    } else {
        *Object = NULL;
    }
    if (*Object) { ((PUNKNOWN)*Object)->AddRef(); return STATUS_SUCCESS; }
    return STATUS_INVALID_PARAMETER;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopology::GetDescription(_Out_ PPCFILTER_DESCRIPTOR* Description)
{
    PAGED_CODE();
    ASSERT(m_pEndpoint);
    *Description = (PPCFILTER_DESCRIPTOR)m_pEndpoint->TopoFilter;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopology::DataRangeIntersection(_In_ ULONG, _In_ PKSDATARANGE, _In_ PKSDATARANGE,
    _In_ ULONG, _Out_opt_ PVOID, _Out_ PULONG ResultantFormatLength)
{
    PAGED_CODE();
    *ResultantFormatLength = 0;
    return STATUS_NOT_IMPLEMENTED;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopology::Init(_In_ PUNKNOWN UnknownAdapter, _In_ PRESOURCELIST, _In_ PPORTTOPOLOGY Port)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(UnknownAdapter);
    m_pPort = Port;
    m_pPort->AddRef();
    // For the two 3.5mm-jack endpoints (Headphones render + headset-mic capture), publish
    // this port's IPortEvents to the adapter so the jack watcher thread can fire
    // JACKINFOCHANGE on each when the plug state changes (auto show/hide + default switch).
    if (m_pEndpoint) {
        PCSSST_ADAPTER adapter = CsSstGetAdapter();
        if (adapter && (m_pEndpoint->TopoFilter == &TopoHeadphonesFilter ||
                        m_pEndpoint->TopoFilter == &TopoMicJackFilter || m_pEndpoint->Hdmi)) {
            PPORTEVENTS pe = nullptr;
            if (NT_SUCCESS(m_pPort->QueryInterface(IID_IPortEvents, (PVOID*)&pe)) && pe) {
                if (m_pEndpoint->TopoFilter == &TopoHeadphonesFilter) {
                    adapter->HpPortEvents = pe;   // released in the destructor
                } else if (m_pEndpoint->Hdmi) {
                    adapter->HdmiPortEvents = pe;
                } else {
                    adapter->McPortEvents = pe;
                }
            }
        }
    }
    DBGPRINT("Topology miniport Init");
    return STATUS_SUCCESS;
}

NTSTATUS
CreateMiniportTopology(_Out_ PUNKNOWN* Unknown, _In_opt_ PUNKNOWN UnknownOuter, _In_ POOL_TYPE,
    _In_ PCSSST_ENDPOINT Endpoint)
{
    PAGED_CODE();
    PCMiniportTopology obj = new (NonPagedPoolNx, CSSST_POOLTAG) CMiniportTopology(UnknownOuter);
    if (!obj) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    obj->SetEndpoint(Endpoint);
    *Unknown = (PUNKNOWN)(PMINIPORTTOPOLOGY)obj;
    (*Unknown)->AddRef();
    return STATUS_SUCCESS;
}

//============================================================================
// Property handlers
//============================================================================
static NTSTATUS
VolumeBasicSupport(_In_ PPCPROPERTY_REQUEST Request)
{
    if (Request->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION)) {
        PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Request->Value;
        desc->AccessFlags     = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
        desc->DescriptionSize = sizeof(KSPROPERTY_DESCRIPTION) +
                                sizeof(KSPROPERTY_MEMBERSHEADER) +
                                sizeof(KSPROPERTY_STEPPING_LONG);
        desc->PropTypeSet.Set   = KSPROPTYPESETID_General;
        desc->PropTypeSet.Id    = VT_I4;
        desc->PropTypeSet.Flags = 0;
        desc->MembersListCount  = 1;
        desc->Reserved          = 0;

        if (Request->ValueSize >= desc->DescriptionSize) {
            PKSPROPERTY_MEMBERSHEADER members = (PKSPROPERTY_MEMBERSHEADER)(desc + 1);
            members->MembersFlags = KSPROPERTY_MEMBER_STEPPEDRANGES;
            members->MembersSize  = sizeof(KSPROPERTY_STEPPING_LONG);
            members->MembersCount = 1;
            members->Flags        = KSPROPERTY_MEMBER_FLAG_BASICSUPPORT_MULTICHANNEL;

            PKSPROPERTY_STEPPING_LONG range = (PKSPROPERTY_STEPPING_LONG)(members + 1);
            range->Bounds.SignedMaximum = 0;              // 0 dB
            range->Bounds.SignedMinimum = -96 * 0x10000;  // -96 dB
            range->SteppingDelta        = 0x10000;        // 1 dB
            range->Reserved             = 0;

            Request->ValueSize = desc->DescriptionSize;
        } else {
            Request->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        }
        return STATUS_SUCCESS;
    }
    if (Request->ValueSize >= sizeof(ULONG)) {
        *(PULONG)Request->Value =
            KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
        Request->ValueSize = sizeof(ULONG);
        return STATUS_SUCCESS;
    }
    Request->ValueSize = 0;
    return STATUS_BUFFER_TOO_SMALL;
}

NTSTATUS
PropertyHandler_Volume(_In_ PPCPROPERTY_REQUEST Request)
{
    CsSstPwrNote(CSSST_PWRNOTE_VOLUME);
    PAGED_CODE();
    CMiniportTopology* that =
        (CMiniportTopology*)(PMINIPORTTOPOLOGY)Request->MajorTarget;
    if (!that) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Request->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        return VolumeBasicSupport(Request);
    }

    LONG channel = (Request->InstanceSize >= sizeof(LONG)) ? *(PLONG)Request->Instance : -1;

    if (Request->Verb & KSPROPERTY_TYPE_GET) {
        if (Request->ValueSize < sizeof(LONG)) { Request->ValueSize = 0; return STATUS_BUFFER_TOO_SMALL; }
        PLONG value = (PLONG)Request->Value;
        if (channel < 0)                    { *value = that->m_Volume[0]; }
        else if (channel < CSSST_CHANNELS)  { *value = that->m_Volume[channel]; }
        else                                { return STATUS_INVALID_PARAMETER; }
        Request->ValueSize = sizeof(LONG);
        return STATUS_SUCCESS;
    }

    if (Request->Verb & KSPROPERTY_TYPE_SET) {
        if (Request->ValueSize < sizeof(LONG)) { return STATUS_BUFFER_TOO_SMALL; }
        LONG value = *(PLONG)Request->Value;
        if (channel >= (LONG)CSSST_CHANNELS) { return STATUS_INVALID_PARAMETER; }
        // Uniform master: any channel's set applies to all. Windows' master-volume
        // scalar only drives channel 0, which would otherwise leave the right channel
        // at unity (unbalanced); a laptop speaker wants a single master level.
        for (ULONG i = 0; i < CSSST_CHANNELS; i++) { that->m_Volume[i] = value; }
        CsSstTopoApplyVolume(that);   // drive the DSP gain (speaker PGA / mic capture)
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS
MuteBasicSupport(_In_ PPCPROPERTY_REQUEST Request)
{
    if (Request->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION)) {
        PKSPROPERTY_DESCRIPTION desc = (PKSPROPERTY_DESCRIPTION)Request->Value;
        desc->AccessFlags     = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
        desc->DescriptionSize = sizeof(KSPROPERTY_DESCRIPTION);
        desc->PropTypeSet.Set   = KSPROPTYPESETID_General;
        desc->PropTypeSet.Id    = VT_BOOL;
        desc->PropTypeSet.Flags = 0;
        desc->MembersListCount  = 0;
        desc->Reserved          = 0;
        Request->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        return STATUS_SUCCESS;
    }
    if (Request->ValueSize >= sizeof(ULONG)) {
        *(PULONG)Request->Value =
            KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT;
        Request->ValueSize = sizeof(ULONG);
        return STATUS_SUCCESS;
    }
    Request->ValueSize = 0;
    return STATUS_BUFFER_TOO_SMALL;
}

// Live jack presence for an endpoint. Integrated endpoints (speaker / mic array) are
// always connected. The TGL 3.5mm headset jack reads the plug state the tglrt5682ctl codec
// driver polls (RT5682 reg 0x00F0 bit4) and publishes to HKLM\SOFTWARE\tglrt5682\
// HeadsetJack (1=plugged). Default 0 (unplugged) when absent, so audio stays on the
// speaker until the codec driver confirms a plug - never routes to a dead jack.
extern "C" ULONG CsSstDiagReadDword(_In_ PCWSTR Name, _In_ ULONG Default);
// Effective jack state (override-aware). HKLM\SOFTWARE\tglrt5682\JackOverride, when present,
// forces the plug state (0=unplugged, non-0=plugged) for TESTING auto-switch without
// physically touching the jack; absent (0xFFFFFFFF sentinel) = use the real HeadsetJack the
// tglrt5682ctl codec driver polls. The jack property handler AND the watcher thread both use this,
// so toggling JackOverride both changes reported presence and fires the change event.
extern "C" ULONG CsSstEffectiveJack(void)
{
    ULONG ov = CsSstDiagReadDword(L"JackOverride", 0xFFFFFFFFu);
    if (ov != 0xFFFFFFFFu) { return (ov != 0) ? 1u : 0u; }
#ifdef CSSST_BUILD_PUJ
    return CsSstDiagReadDword(L"HeadsetJack", 0) & 3;
#else
    return (CsSstDiagReadDword(L"HeadsetJack", 0) != 0) ? 1u : 0u;
#endif
}
static BOOLEAN CsSstEndpointConnected(_In_ PCSSST_ENDPOINT ep)
{
    if (ep->Hdmi) {   // the display codec's last presence scan (watcher thread)
        PCSSST_ADAPTER adapter = CsSstGetAdapter();
        PCSSST_DSP dsp = adapter ? (PCSSST_DSP)adapter->Dsp : nullptr;
        return (dsp && dsp->HdmiConnected) ? TRUE : FALSE;
    }
    if (ep->JackConnType == eConnType3Point5mm) {
#ifdef CSSST_BUILD_PUJ
        return (CsSstEffectiveJack() & (ep->Capture ? 2u : 1u)) != 0;
#else
        return CsSstEffectiveJack() ? TRUE : FALSE;
#endif
    }
    return ep->JackIsConnected;
}

NTSTATUS
PropertyHandler_Jack(_In_ PPCPROPERTY_REQUEST Request)
{
    CsSstPwrNote(CSSST_PWRNOTE_JACK);
    PAGED_CODE();

    if (Request->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Request->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION)) {
            PKSPROPERTY_DESCRIPTION d = (PKSPROPERTY_DESCRIPTION)Request->Value;
            d->AccessFlags       = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            d->DescriptionSize   = sizeof(KSPROPERTY_DESCRIPTION);
            d->PropTypeSet.Set   = KSPROPTYPESETID_General;
            d->PropTypeSet.Id    = VT_ILLEGAL;
            d->PropTypeSet.Flags = 0;
            d->MembersListCount  = 0;
            d->Reserved          = 0;
            Request->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_SUCCESS;
        }
        if (Request->ValueSize >= sizeof(ULONG)) {
            *(PULONG)Request->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            Request->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        Request->ValueSize = 0;
        return STATUS_BUFFER_TOO_SMALL;
    }

    if (!(Request->Verb & KSPROPERTY_TYPE_GET)) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    CMiniportTopology* that = (CMiniportTopology*)(PMINIPORTTOPOLOGY)Request->MajorTarget;
    if (!that || !that->GetEndpoint()) {
        return STATUS_INVALID_PARAMETER;
    }
    PCSSST_ENDPOINT ep = that->GetEndpoint();

    // --- KSPROPERTY_JACK_DESCRIPTION2: advertise presence-detect for the 3.5mm jacks so
    //     Windows honours IsConnected=FALSE and marks them "not plugged in" (unplugged).
    //     Integrated endpoints (speaker / mic array) report no presence-detect -> stay active.
    if (Request->PropertyItem && Request->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION2) {
        const ULONG outSize2 = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION2);
        if (Request->ValueSize == 0) { Request->ValueSize = outSize2; return STATUS_BUFFER_OVERFLOW; }
        if (Request->ValueSize < outSize2) { return STATUS_BUFFER_TOO_SMALL; }
        PKSMULTIPLE_ITEM mi2 = (PKSMULTIPLE_ITEM)Request->Value;
        mi2->Size = outSize2; mi2->Count = 1;
        PKSJACK_DESCRIPTION2 jd2 = (PKSJACK_DESCRIPTION2)(mi2 + 1);
        RtlZeroMemory(jd2, sizeof(*jd2));
        jd2->DeviceStateInfo  = 0;
        jd2->JackCapabilities = (ep->JackConnType == eConnType3Point5mm || ep->Hdmi)
                                ? JACKDESC2_PRESENCE_DETECT_CAPABILITY : 0u;
        Request->ValueSize = outSize2;
        return STATUS_SUCCESS;
    }

    const ULONG count   = 1;
    const ULONG outSize = sizeof(KSMULTIPLE_ITEM) + count * sizeof(KSJACK_DESCRIPTION);

    if (Request->ValueSize == 0) {           // size query
        Request->ValueSize = outSize;
        return STATUS_BUFFER_OVERFLOW;
    }
    if (Request->ValueSize < outSize) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    PKSMULTIPLE_ITEM mi = (PKSMULTIPLE_ITEM)Request->Value;
    mi->Size  = outSize;
    mi->Count = count;

    PKSJACK_DESCRIPTION jd = (PKSJACK_DESCRIPTION)(mi + 1);
    RtlZeroMemory(jd, sizeof(*jd));
    jd->ChannelMapping = ep->Capture ? 0u : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
    jd->Color          = ep->JackColor;
    jd->ConnectionType = ep->JackConnType;
    jd->GeoLocation    = ep->JackGeoLoc;
    jd->GenLocation    = eGenLocPrimaryBox;
    jd->PortConnection = ep->Hdmi ? ePortConnJack : ePortConnIntegratedDevice;
    jd->IsConnected    = CsSstEndpointConnected(ep);   // live state for the 3.5mm jack / HDMI

    Request->ValueSize = outSize;
    return STATUS_SUCCESS;
}

// KSPROPERTY_AUDIO_MIC_ARRAY_GEOMETRY: a 2-mic linear array. Supplying this makes the
// audio engine treat the endpoint as a real mic array and open it at its native 2
// channels (and downmix for mono apps) - without it the engine opens a plain mic mono,
// which mismatches the SOF DMIC's fixed 2 channels. Two omnidirectional mics ~40 mm apart.
NTSTATUS
PropertyHandler_MicArrayGeometry(_In_ PPCPROPERTY_REQUEST Request)
{
    CsSstPwrNote(CSSST_PWRNOTE_GEOMETRY);
    PAGED_CODE();
    if (Request->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (Request->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION)) {
            PKSPROPERTY_DESCRIPTION d = (PKSPROPERTY_DESCRIPTION)Request->Value;
            d->AccessFlags       = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            d->DescriptionSize   = sizeof(KSPROPERTY_DESCRIPTION);
            d->PropTypeSet.Set   = KSPROPTYPESETID_General;
            d->PropTypeSet.Id    = VT_ILLEGAL;
            d->PropTypeSet.Flags = 0;
            d->MembersListCount  = 0;
            d->Reserved          = 0;
            Request->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
            return STATUS_SUCCESS;
        }
        if (Request->ValueSize >= sizeof(ULONG)) {
            *(PULONG)Request->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            Request->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        Request->ValueSize = 0;
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (!(Request->Verb & KSPROPERTY_TYPE_GET)) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    // 2 microphones: we present a 2-channel mic array to Windows (the DSP captures 4ch
    // internally but the driver reduces 4ch->2ch; the shared-mode engine refuses a 4ch
    // mic). Geometry mic count matches the presented 2ch so the engine accepts the array.
    const ULONG nMics   = 2;
    const ULONG outSize = sizeof(KSAUDIO_MIC_ARRAY_GEOMETRY) +
                          (nMics - 1) * sizeof(KSAUDIO_MICROPHONE_COORDINATES);
    if (Request->ValueSize == 0) { Request->ValueSize = outSize; return STATUS_BUFFER_OVERFLOW; }
    if (Request->ValueSize < outSize) { return STATUS_BUFFER_TOO_SMALL; }

    PKSAUDIO_MIC_ARRAY_GEOMETRY g = (PKSAUDIO_MIC_ARRAY_GEOMETRY)Request->Value;
    RtlZeroMemory(g, outSize);
    g->usVersion             = 0x0100;
    g->usMicArrayType        = (USHORT)KSMICARRAY_MICARRAYTYPE_LINEAR;
    g->wVerticalAngleBegin   = -90;
    g->wVerticalAngleEnd     =  90;
    g->wHorizontalAngleBegin = -90;
    g->wHorizontalAngleEnd   =  90;
    g->usFrequencyBandLo     = 20;
    g->usFrequencyBandHi     = 20000;
    g->usNumberOfMicrophones = (USHORT)nMics;
    g->KsMicCoord[0].usType  = (USHORT)KSMICARRAY_MICTYPE_OMNIDIRECTIONAL;
    g->KsMicCoord[0].wXCoord = -20;        // mm
    g->KsMicCoord[1].usType  = (USHORT)KSMICARRAY_MICTYPE_OMNIDIRECTIONAL;
    g->KsMicCoord[1].wXCoord =  20;        // mm
    Request->ValueSize = outSize;
    return STATUS_SUCCESS;
}

NTSTATUS
PropertyHandler_Mute(_In_ PPCPROPERTY_REQUEST Request)
{
    CsSstPwrNote(CSSST_PWRNOTE_MUTE);
    PAGED_CODE();
    CMiniportTopology* that =
        (CMiniportTopology*)(PMINIPORTTOPOLOGY)Request->MajorTarget;
    if (!that) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Request->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        return MuteBasicSupport(Request);
    }

    LONG channel = (Request->InstanceSize >= sizeof(LONG)) ? *(PLONG)Request->Instance : -1;

    if (Request->Verb & KSPROPERTY_TYPE_GET) {
        if (Request->ValueSize < sizeof(LONG)) { Request->ValueSize = 0; return STATUS_BUFFER_TOO_SMALL; }
        PLONG value = (PLONG)Request->Value;
        if (channel < 0)                    { *value = that->m_Mute[0]; }
        else if (channel < CSSST_CHANNELS)  { *value = that->m_Mute[channel]; }
        else                                { return STATUS_INVALID_PARAMETER; }
        Request->ValueSize = sizeof(LONG);
        return STATUS_SUCCESS;
    }

    if (Request->Verb & KSPROPERTY_TYPE_SET) {
        if (Request->ValueSize < sizeof(LONG)) { return STATUS_BUFFER_TOO_SMALL; }
        LONG value = *(PLONG)Request->Value;
        if (channel >= (LONG)CSSST_CHANNELS) { return STATUS_INVALID_PARAMETER; }
        for (ULONG i = 0; i < CSSST_CHANNELS; i++) { that->m_Mute[i] = value; }   // uniform
        CsSstTopoApplyVolume(that);   // mute/unmute the DSP gain (speaker PGA / mic capture)
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}
