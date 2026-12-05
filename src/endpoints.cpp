/*++
    endpoints.cpp - the audio endpoints this driver exposes.

    Jack metadata is representative for a laptop-class SST codec: integrated
    speaker + mic array (not removable), and 3.5mm headphone/mic jacks.

    The 3.5mm jacks are driven by the RT5682 codec, which is DARK on Windows on
    this CML Chromebook (it ACKs I2C but its register core outputs zeros - proven
    at the wire with a GPIO bit-bang logic analyzer; see rt5682 analysis). So the
    jack render/capture paths cannot work. We therefore report the two jack
    endpoints as NOT CONNECTED (IsConnected = FALSE): Windows keeps them visible
    (the jack is represented) but marks them "not plugged in" - greyed out, never
    the default - so playback/record stay on the working integrated speaker + DMIC
    mic array. The integrated endpoints report connected.
--*/
#include "endpoints.h"

// COLORREF is 0x00BBGGRR
#define CLR_NONE     0x00000000u
#define CLR_GREEN    0x0000FF00u   // headphone jack
#define CLR_PINK     0x00CB99FFu   // mic jack

const CSSST_ENDPOINT g_Endpoints[] =
{
    // Speaker (internal render) - integrated MAX98357A on SSP1. WORKS.
    { L"WaveSpeaker", L"TopologySpeaker", FALSE,
      &WaveRenderFilter, &TopoSpeakerFilter,
      KSPIN_WAVE_RENDER_BRIDGE, KSPIN_TOPO_R_BRIDGE,
      CLR_NONE, eConnTypeOtherAnalog, eGeoLocNotApplicable, TRUE },

    // Microphone array (internal capture) - integrated DMIC. WORKS.
    { L"WaveMicArray", L"TopologyMicArray", TRUE,
      &WaveCaptureFilter, &TopoMicArrayFilter,
      KSPIN_WAVE_CAPTURE_BRIDGE, KSPIN_TOPO_C_BRIDGE,
      CLR_NONE, eConnTypeOtherAnalog, eGeoLocNotApplicable, TRUE },

    // --- RT5682 3.5mm JACK ENDPOINTS ---
    // Both platforms. Live plug state comes from <diag key>\HeadsetJack (RT5682 reg 0x00F0
    // bit4, polled + published by the codec-side driver: tglrt5682ctl on TGL, cmlrt5682ctl on CML)
    // and is read dynamically by the jack property handler; the JackIsConnected field here
    // is only the compile-time fallback. (CML enumerates them since the 0x01DB/0x0111 HP
    // logic fix made the RT5682 headset output work, 2026-10-28.)
    { L"WaveHeadphones", L"TopologyHeadphones", FALSE,
      &WaveRenderFilter, &TopoHeadphonesFilter,
      KSPIN_WAVE_RENDER_BRIDGE, KSPIN_TOPO_R_BRIDGE,
      CLR_GREEN, eConnType3Point5mm, eGeoLocFront, FALSE },

    // Headset microphone (capture) jack - RT5682 ADC on SSP0 (full-duplex with the
    // headphone playback).
    { L"WaveMicJack", L"TopologyMicJack", TRUE,
      &WaveCaptureFilter, &TopoMicJackFilter,
      KSPIN_WAVE_CAPTURE_BRIDGE, KSPIN_TOPO_C_BRIDGE,
      CLR_PINK, eConnType3Point5mm, eGeoLocFront, FALSE },

    // HDMI/DisplayPort (CML only) - the GPU's display-audio codec on HD-Audio link 0, fed by
    // the DSP's HDMI pipeline; Windows names it "Digital Output". Presence comes from the codec
    // (device list + ELD, cross-checked against the attached displays), polled by the CML
    // watcher thread, which fires the jack-change event.
    { L"WaveHdmi", L"TopologyHdmi", FALSE,
      &WaveHdmiFilter, &TopoHdmiFilter,
      KSPIN_WAVE_RENDER_BRIDGE, KSPIN_TOPO_R_BRIDGE,
      CLR_NONE, eConnTypeOtherDigital, eGeoLocHDMI, FALSE, TRUE },
};
const ULONG g_EndpointCount = SIZEOF_ARRAY(g_Endpoints);
