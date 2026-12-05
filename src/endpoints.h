/*++
    endpoints.h - table of audio endpoints this driver exposes.

    Each endpoint is a Wave (WaveRT) + Topology subdevice pair. The generic
    miniports (minwavert and mintopo) are driven entirely by one of these
    descriptors, so adding an endpoint is a table entry + its filter descriptors.
--*/
#ifndef _CSSST_ENDPOINTS_H_
#define _CSSST_ENDPOINTS_H_

#include "common.h"
#include <ksmedia.h>

typedef struct _CSSST_ENDPOINT {
    PCWSTR                      WaveName;      // PcRegisterSubdevice name (matches INF)
    PCWSTR                      TopoName;
    BOOLEAN                     Capture;       // FALSE = render, TRUE = capture
    const PCFILTER_DESCRIPTOR*  WaveFilter;
    const PCFILTER_DESCRIPTOR*  TopoFilter;
    ULONG                       WaveBridgePin; // bridge pin id on the wave filter
    ULONG                       TopoBridgePin; // bridge pin id on the topology filter

    // Jack presence (reported on the physical pin via KSPROPERTY_JACK_DESCRIPTION)
    ULONG                       JackColor;     // RGB; 0 for integrated/unknown
    EPcxConnectionType          JackConnType;
    EPcxGeoLocation             JackGeoLoc;
    BOOLEAN                     JackIsConnected;

    // HDMI/DisplayPort output through the display-audio codec (CML only): presence
    // and stream routing come from the codec instead of the fields above.
    BOOLEAN                     Hdmi;
} CSSST_ENDPOINT, *PCSSST_ENDPOINT;

// The endpoint table (defined in endpoints.cpp).
extern const CSSST_ENDPOINT g_Endpoints[];
extern const ULONG          g_EndpointCount;

// Filter descriptors (defined in minwavert.cpp / mintopo.cpp).
extern const PCFILTER_DESCRIPTOR WaveRenderFilter;
extern const PCFILTER_DESCRIPTOR WaveHdmiFilter;
extern const PCFILTER_DESCRIPTOR WaveCaptureFilter;
extern const PCFILTER_DESCRIPTOR TopoSpeakerFilter;
extern const PCFILTER_DESCRIPTOR TopoHeadphonesFilter;
extern const PCFILTER_DESCRIPTOR TopoMicArrayFilter;
extern const PCFILTER_DESCRIPTOR TopoMicJackFilter;
extern const PCFILTER_DESCRIPTOR TopoHdmiFilter;

#endif // _CSSST_ENDPOINTS_H_
