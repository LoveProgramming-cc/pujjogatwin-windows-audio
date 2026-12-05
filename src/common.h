/*++
    Chromebook audio driver (Intel cAVS DSP + Sound Open Firmware).
    common.h - shared includes, pool tags, logging, project GUIDs.
--*/

#ifndef _CSSST_COMMON_H_
#define _CSSST_COMMON_H_

#include <ntddk.h>
#include <wdm.h>
#include <windef.h>
#include <portcls.h>
#include <ksdebug.h>

// ---- identity -------------------------------------------------------------
// The same source tree builds two separate, distinct driver binaries/services:
//   - default            -> cmlrt5682 ("CML Chromebook Audio", DEV_02C8)
//   - -DCSSST_BUILD_TGL  -> tglrt5682 ("TGL Chromebook Audio", DEV_A0C8)
// Only identity strings (service/binary name, debug tag, diagnostics registry
// key, the companion *ctl driver's link key) differ by build; all platform logic is shared and selected at run time
// from the PnP id (the per-build INF scopes which hardware each binary binds).
#define CSSST_POOLTAG   'TSSc'   // "cSST"
#if defined(CSSST_BUILD_PUJ)
#define CSSST_DRIVER_NAME    "pujaudio"
#define CSSST_DRIVER_NAME_W  L"pujaudio"
#define CSSST_DBG_TAG        "[pujaudio] "
#define CSSST_CTL_KEY_W      L"\\Registry\\Machine\\SOFTWARE\\pujaudio"
#elif defined(CSSST_BUILD_TGL)
#define CSSST_DRIVER_NAME    "tglrt5682"
#define CSSST_DRIVER_NAME_W  L"tglrt5682"
#define CSSST_DBG_TAG        "[tglrt5682] "
#define CSSST_CTL_KEY_W      L"\\Registry\\Machine\\SOFTWARE\\tglrt5682ctl"
#else
#define CSSST_DRIVER_NAME    "cmlrt5682"
#define CSSST_DRIVER_NAME_W  L"cmlrt5682"
#define CSSST_DBG_TAG        "[cmlrt5682] "
#define CSSST_CTL_KEY_W      L"\\Registry\\Machine\\SOFTWARE\\cmlrt5682ctl"
#endif

// ---- logging --------------------------------------------------------------
// Use the kernel debugger / WPP later; a trivial macro for now.
#if DBG
#define DBGPRINT(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_INFO_LEVEL, \
               CSSST_DBG_TAG fmt "\n", __VA_ARGS__)
#else
#define DBGPRINT(fmt, ...)
#endif

// How many subdevices StartDevice may register (wave + topo per endpoint).
#define CSSST_MAX_MINIPORTS 16

// ---- platform selection (chosen at StartDevice from the PnP id) -----------
typedef enum _CSSST_PLATFORM {
    CsSstPlatformUnknown = 0,
    CsSstPlatformSkl,     // 9D70  (cAVS 1.5)
    CsSstPlatformKbl,     // 9D71  (cAVS 1.5)
    CsSstPlatformApl,     // 5A98 (Broxton / Apollo Lake, cAVS 1.5)
    CsSstPlatformCml,     // 02C8 (Comet Lake / CNL family, cAVS 1.8)
    CsSstPlatformTgl,     // A0C8 (Tiger Lake-LP, cAVS 2.0)
    CsSstPlatformAdln,    // Alder Lake-N 8086:54C8
} CSSST_PLATFORM;

// ---- WaveRT filter pin ids (per direction) --------------------------------
// Render:  host(IN, from mixer) -> bridge(OUT, to topology)
enum { KSPIN_WAVE_RENDER_HOST = 0, KSPIN_WAVE_RENDER_BRIDGE = 1 };
// Capture: bridge(IN, from topology) -> host(OUT, to recorder)
enum { KSPIN_WAVE_CAPTURE_BRIDGE = 0, KSPIN_WAVE_CAPTURE_HOST = 1 };

// ---- Topology filter pin ids (per direction) ------------------------------
// Render:  bridge(IN, from wave) -> phys(OUT, to speaker/headphones)
enum { KSPIN_TOPO_R_BRIDGE = 0, KSPIN_TOPO_R_PHYS = 1 };
// Capture: phys(IN, from mic) -> bridge(OUT, to wave)
enum { KSPIN_TOPO_C_PHYS = 0, KSPIN_TOPO_C_BRIDGE = 1 };

// ---- Topology node ids (same layout for every endpoint) -------------------
enum {
    KSNODE_TOPO_VOLUME = 0,
    KSNODE_TOPO_MUTE   = 1,
    KSNODE_TOPO_NODE_COUNT
};

// ---- default stream format ------------------------------------------------
#define CSSST_SAMPLE_RATE   48000
#define CSSST_CHANNELS      2
#define CSSST_BITS          16
#define CSSST_MIN_FRAMES    128   // notification granularity helper

#endif // _CSSST_COMMON_H_
