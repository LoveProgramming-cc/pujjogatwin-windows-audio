/*++
    dsp/hda_codec.cpp - HD-Audio link and display-audio (HDMI/DP) codec access.

    On cAVS the GPU's display-audio codec ("iDisp") sits on HD-Audio link 0 of the
    audio controller this driver owns. This file powers that link up (multi-link
    capability), detects the codecs on it (STATESTS), sends codec verbs over the
    controller's immediate command interface (IC/IR/IRS, no CORB/RIRB DMA rings),
    brings the Intel display codec up and reads the connected sink's ELD.

    Register layout, verbs and the Intel display-codec bring-up order follow the
    HD-Audio specification and the Linux HD-Audio code (sound/hda/ext/
    hdac_ext_controller.c, sound/pci/hda/patch_hdmi.c intel_hsw_common_init) as a
    specification; no GPL code is copied. Register map: dsp/hda_regs.h.
--*/
#include "sst_dsp.h"
#include "hda_regs.h"

extern "C" VOID CsSstPublishMemDump(_In_ PCWSTR Prefix, _In_reads_(Count) const ULONG* Data, _In_ ULONG Count);

// Display-audio codec address on link 0 (Linux: "hda codecs found, mask 4").
#define CSSST_IDISP_CODEC_ADDR  2

// Codec verbs (HD-Audio spec section 7.3.3; names as in include/sound/hda_verbs.h).
#define HDA_VERB_GET_PARAM          0xF00
#define HDA_VERB_GET_CONN_LIST      0xF02
#define HDA_VERB_GET_POWER          0xF05
#define HDA_VERB_GET_PIN_SENSE      0xF09
#define HDA_VERB_GET_HDMI_DIP_SIZE  0xF2E
#define HDA_VERB_GET_HDMI_ELDD      0xF2F
#define HDA_VERB_SET_POWER          0x705
#define HDA_VERB_SET_DEVICE_SEL     0x735
#define HDA_VERB_GET_CONN_SEL       0xF01
#define HDA_VERB_GET_PIN_CTL        0xF07
#define HDA_VERB_GET_DIGI1          0xF0D
#define HDA_VERB_SET_CONN_SEL       0x701
#define HDA_VERB_SET_STREAM         0x706
#define HDA_VERB_SET_PIN_CTL        0x707
#define HDA_VERB_SET_CVT_CHCNT      0x72D
#define HDA_VERB_SET_DIP_INDEX      0x730
#define HDA_VERB_SET_DIP_DATA       0x731
#define HDA_VERB_SET_DIP_XMIT       0x732
#define HDA_VERB_SET_CHAN_SLOT      0x734
#define HDA_VERB_SET_DIGI3          0x73E
#define HDA_VERB_SET_FORMAT         0x200       // 4-bit verb 0x2, 16-bit payload
#define HDA_VERB_SET_AMP            0x300       // 4-bit verb 0x3, 16-bit payload
#define HDA_AMP_OUT_UNMUTE          0xB000
#define HDA_PINCTL_OUT_EN           0x40
#define HDA_PINCTL_EPT              0x03
#define HDA_DIG3_ICT                0x0F
#define HDA_DIPXMIT_DISABLE         0x00
#define HDA_DIPXMIT_BEST            0xC0
#define HDA_PAR_VENDOR_ID           0x00
#define HDA_PAR_NODE_COUNT          0x04
#define HDA_PAR_WCAPS               0x09
#define HDA_PAR_CONNLIST_LEN        0x0E
#define HDA_PAR_DEVLIST_LEN         0x15
#define HDA_WCAP_TYPE(w)            (((w) >> 20) & 0xF)
#define HDA_WCAP_POWER              (1u << 10)
#define HDA_WID_AUD_OUT             0x0
#define HDA_WID_PIN                 0x4
#define HDA_VERB_GET_DEVICE_LIST    0xF36
#define HDA_PINSENSE_PD             (1u << 31)
#define HDA_PINSENSE_ELDV           (1u << 30)
#define HDA_ELDD_VALID              (1u << 31)
#define HDA_DIPSIZE_ELD_BUF         0x08

// Intel display codec vendor verbs: enable the 2nd/3rd pins+converters and DP1.2 (MST).
#define INTEL_GET_VENDOR_VERB       0xF81
#define INTEL_SET_VENDOR_VERB       0x781
#define INTEL_EN_ALL_PIN_CVTS       0x01
#define INTEL_EN_DP12               0x02

_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS
CsSstHdaCodecVerb(_In_ PCSSST_DSP Dsp, _In_ ULONG Verb, _Out_ ULONG* Response)
{
    *Response = 0xFFFFFFFF;
    if (!Dsp->HdaBarBase) { return STATUS_DEVICE_NOT_READY; }

    // Wait for any previous command to leave the interface. A verb nobody answers (e.g. to a
    // node the codec does not have) leaves ICB set forever; clear it rather than failing every
    // later command.
    ULONG us = 0;
    while (CsSstHdaRead16(Dsp, HDA_REG_IRS) & HDA_IRS_BUSY) {
        if (++us > 1000) {
            CsSstHdaWrite16(Dsp, HDA_REG_IRS, (USHORT)(CsSstHdaRead16(Dsp, HDA_REG_IRS) & ~HDA_IRS_BUSY));
            break;
        }
        KeStallExecutionProcessor(1);
    }
    // Clear a stale response, post the verb, then start it.
    CsSstHdaWrite16(Dsp, HDA_REG_IRS, (USHORT)(CsSstHdaRead16(Dsp, HDA_REG_IRS) | HDA_IRS_VALID));
    CsSstHdaWrite32(Dsp, HDA_REG_IC, Verb);
    CsSstHdaWrite16(Dsp, HDA_REG_IRS, (USHORT)(CsSstHdaRead16(Dsp, HDA_REG_IRS) | HDA_IRS_BUSY));

    for (us = 0; us < 1000; us++) {
        if (CsSstHdaRead16(Dsp, HDA_REG_IRS) & HDA_IRS_VALID) {
            *Response = CsSstHdaRead32(Dsp, HDA_REG_IR);
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_IO_TIMEOUT;
}

// Verb to the display codec; returns the response (0xFFFFFFFF on failure).
static ULONG Idisp(_In_ PCSSST_DSP Dsp, _In_ ULONG Nid, _In_ ULONG Verb, _In_ ULONG Payload)
{
    ULONG r;
    (VOID)CsSstHdaCodecVerb(Dsp, HDA_VERB(CSSST_IDISP_CODEC_ADDR, Nid, Verb, Payload), &r);
    return r;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdaLinkPowerUp(_In_ PCSSST_DSP Dsp, _Out_ ULONG* CodecMask)
{
    PAGED_CODE();
    *CodecMask = 0;
    if (!Dsp->HdaBarBase || !Dsp->HdaMlBase) { return STATUS_DEVICE_CONFIGURATION_ERROR; }

    const ULONG link = Dsp->HdaMlBase + HDA_ML_LINK(0);
    CsSstHdaUpdateBits32(Dsp, link + HDA_ML_LCTL, HDA_ML_LCTL_SPA, HDA_ML_LCTL_SPA);
    NTSTATUS st = STATUS_IO_TIMEOUT;
    for (ULONG i = 0; i < 500; i++) {
        if (CsSstHdaRead32(Dsp, link + HDA_ML_LCTL) & HDA_ML_LCTL_CPA) { st = STATUS_SUCCESS; break; }
        KeStallExecutionProcessor(10);
    }
    // No output stream is mapped onto the link until a stream is set up.
    CsSstHdaWrite16(Dsp, link + HDA_ML_LOSIDV, 0);

    // Codecs report presence within 521 us of the link coming up (HD-Audio spec 4.3).
    KeStallExecutionProcessor(600);
    USHORT mask = CsSstHdaRead16(Dsp, HDA_REG_STATESTS);
    CsSstHdaWrite16(Dsp, HDA_REG_STATESTS, mask);   // write-1-to-clear
    *CodecMask = mask;
    return st;
}

// Intel vendor bits EN_ALL_PIN_CVTS | EN_DP12 + function group D0. All pins + converters and
// DP1.2, as Linux sets them: Kled's display output is DP MST, and only in DP1.2 mode does the
// pin's device list report the sink. The graphics driver resets the vendor register on a display
// mode-set (the codec then falls back to one converter + one pin at different node ids), so this
// is re-issued before every presence scan and stream start - Linux re-issues it before every D0
// transition (haswell_set_power_state).
static VOID HdmiEnableAll(_In_ PCSSST_DSP Dsp)
{
    // DP1.2 is required for audio, not only for presence: with the register at its default the
    // codec still reports the sink (pin sense) but the TV stays silent.
    const ULONG bits = INTEL_EN_ALL_PIN_CVTS | INTEL_EN_DP12;
    ULONG v = Idisp(Dsp, Dsp->HdmiVendorNid, INTEL_GET_VENDOR_VERB, 0);
    if (v != 0xFFFFFFFF && (v & bits) != bits) {
        (VOID)Idisp(Dsp, Dsp->HdmiVendorNid, INTEL_SET_VENDOR_VERB, (v | bits) & 0xFF);
    }
    (VOID)Idisp(Dsp, 1, HDA_VERB_SET_POWER, 0);   // AFG -> D0
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdmiCodecInit(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    Dsp->HdmiCodecReady = FALSE;
    Dsp->HdmiConnected  = FALSE;
    if (!Dsp->HdaBarBase) { return STATUS_DEVICE_NOT_READY; }

    // HdmiLink: ML cap offset, link count-1, link 0 LCAP, LCTL before, LCTL after, power-up
    // status, STATESTS codec mask.
    ULONG ml[7] = { Dsp->HdaMlBase, 0, 0, 0, 0, 0, 0 };
    if (Dsp->HdaMlBase) {
        const ULONG link = Dsp->HdaMlBase + HDA_ML_LINK(0);
        ml[1] = CsSstHdaRead32(Dsp, Dsp->HdaMlBase + HDA_ML_MLCD);
        ml[2] = CsSstHdaRead32(Dsp, link + HDA_ML_LCAP);
        ml[3] = CsSstHdaRead32(Dsp, link + HDA_ML_LCTL);
        ULONG mask = 0;
        ml[5] = (ULONG)CsSstHdaLinkPowerUp(Dsp, &mask);
        ml[4] = CsSstHdaRead32(Dsp, link + HDA_ML_LCTL);
        ml[6] = mask;
    }
    CsSstPublishMemDump(L"HdmiLink", ml, 7);
    // STATESTS is write-1-to-clear and the codec reports only once per link/codec reset. An init
    // that found the codec but got no answer to its verbs (right after S3 resume) has consumed
    // that report, so a retry addresses a codec seen before directly - one that is still not
    // ready just times out the first verb.
    if (ml[6] & (1u << CSSST_IDISP_CODEC_ADDR)) { Dsp->HdmiCodecSeen = TRUE; }
    if (!Dsp->HdmiCodecSeen) {
        DBGPRINT("hdmi: display codec not present (STATESTS=0x%x)", ml[6]);
        return STATUS_NO_SUCH_DEVICE;
    }

    Dsp->HdmiVendorId = Idisp(Dsp, 0, HDA_VERB_GET_PARAM, HDA_PAR_VENDOR_ID);
    if ((Dsp->HdmiVendorId >> 16) != 0x8086) { return STATUS_NOT_SUPPORTED; }
    // Vendor-verb node: Kaby Lake/Comet Lake 0x08, Cannon Lake/Gemini Lake 0x0B, Ice Lake on 0x02.
    ULONG dev = Dsp->HdmiVendorId & 0xFFFF;
    ULONG vendorNid = (dev <= 0x280B) ? 0x08 : (dev <= 0x280D) ? 0x0B : 0x02;

    // Unhide the 2nd/3rd pins + converters and enable DP1.2 (MST device lists), then function
    // group and every widget with power control to D0.
    Dsp->HdmiVendorNid = (UCHAR)vendorNid;
    HdmiEnableAll(Dsp);

    // On Kaby Lake/Comet Lake the reported node count depends on the vendor register (2 nodes
    // until the 2nd/3rd pins and converters are enabled), so probe the fixed Intel widget range
    // 0x02-0x07 directly by widget caps. Ice Lake and later report their whole range (Tiger
    // Lake: 0x02-0x0F, vendor widget 0x02, converters 0x03/05/07/09, pins 0x04/06/08/0A-0F).
    // Never address nodes the codec lacks: it does not answer them (the command hangs).
    ULONG nodes = Idisp(Dsp, 1, HDA_VERB_GET_PARAM, HDA_PAR_NODE_COUNT);
    ULONG lastNid = 7;
    if (vendorNid == 0x02 && nodes != 0xFFFFFFFF && (nodes & 0xFF) != 0) {
        lastNid = min(((nodes >> 16) & 0xFF) + (nodes & 0xFF) - 1, 0x0FUL);
    }
    Dsp->HdmiNumCvts = 0;
    Dsp->HdmiNumPins = 0;
    for (ULONG nid = 2; nid <= lastNid; nid++) {
        ULONG wcaps = Idisp(Dsp, nid, HDA_VERB_GET_PARAM, HDA_PAR_WCAPS);
        if (wcaps == 0xFFFFFFFF || wcaps == 0) { continue; }
        if (wcaps & HDA_WCAP_POWER) { (VOID)Idisp(Dsp, nid, HDA_VERB_SET_POWER, 0); }
        if (HDA_WCAP_TYPE(wcaps) == HDA_WID_AUD_OUT && Dsp->HdmiNumCvts < ARRAYSIZE(Dsp->HdmiCvtNid)) {
            Dsp->HdmiCvtNid[Dsp->HdmiNumCvts++] = (UCHAR)nid;
        } else if (HDA_WCAP_TYPE(wcaps) == HDA_WID_PIN && Dsp->HdmiNumPins < ARRAYSIZE(Dsp->HdmiPinNid)) {
            ULONG devlen = Idisp(Dsp, nid, HDA_VERB_GET_PARAM, HDA_PAR_DEVLIST_LEN);
            Dsp->HdmiPinDevs[Dsp->HdmiNumPins] = (devlen == 0xFFFFFFFF) ? 1 : (UCHAR)((devlen & 0x3F) + 1);
            Dsp->HdmiPinNid[Dsp->HdmiNumPins++] = (UCHAR)nid;
        }
    }

    // HdmiCodec: vendor id, node count, AFG power state, #cvts|#pins<<8, cvt nids, pin nids (4
    // per dword).
    ULONG cd[8] = { Dsp->HdmiVendorId, nodes, Idisp(Dsp, 1, HDA_VERB_GET_POWER, 0),
                    Dsp->HdmiNumCvts | (Dsp->HdmiNumPins << 8), 0, 0, 0, 0 };
    for (ULONG i = 0; i < 4; i++) { cd[4] |= (ULONG)Dsp->HdmiCvtNid[i] << (i * 8); }
    for (ULONG i = 0; i < Dsp->HdmiNumPins; i++) { cd[5 + i / 4] |= (ULONG)Dsp->HdmiPinNid[i] << ((i % 4) * 8); }
    CsSstPublishMemDump(L"HdmiCodec", cd, 8);

    Dsp->HdmiCodecReady = (Dsp->HdmiNumCvts > 0 && Dsp->HdmiNumPins > 0);
    DBGPRINT("hdmi: codec 0x%08x ready=%d cvts=%lu pins=%lu",
             Dsp->HdmiVendorId, Dsp->HdmiCodecReady, Dsp->HdmiNumCvts, Dsp->HdmiNumPins);
    return Dsp->HdmiCodecReady ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

// Read the ELD of the currently selected device entry of Pin into Dsp->HdmiEld.
static BOOLEAN HdmiReadEld(_In_ PCSSST_DSP Dsp, _In_ ULONG Pin)
{
    ULONG size = Idisp(Dsp, Pin, HDA_VERB_GET_HDMI_DIP_SIZE, HDA_DIPSIZE_ELD_BUF) & 0xFF;
    if (size == 0 || size == 0xFF) { size = sizeof(Dsp->HdmiEld); }
    if (size > sizeof(Dsp->HdmiEld)) { size = sizeof(Dsp->HdmiEld); }
    for (ULONG i = 0; i < size; i++) {
        ULONG v = Idisp(Dsp, Pin, HDA_VERB_GET_HDMI_ELDD, i);
        if (v == 0xFFFFFFFF || !(v & HDA_ELDD_VALID)) {
            if (i < 8) { return FALSE; }   // header unreadable
            size = i;
            break;
        }
        Dsp->HdmiEld[i] = (UCHAR)v;
    }
    Dsp->HdmiEldSize = size;
    // ELD header (4 bytes) + baseline block: [5] bits 3:2 = conn_type, [7] = speaker allocation.
    Dsp->HdmiConnType = (Dsp->HdmiEld[5] >> 2) & 0x3;
    Dsp->HdmiSpkAlloc = Dsp->HdmiEld[7] & 0x7F;
    return TRUE;
}

// Presence of every device entry of every pin, 2 bits per entry (bit 0 = sink present, bit 1 =
// ELD valid), entry d of pin p at bit 6p + 2d. A DP1.2 pin with a device list reports it in the
// list (GET_DEVICE_LIST, the HD-Audio DP1.2 layout: 4 bits per entry, PD in bit 0, ELDV in
// bit 1) - its per-entry pin sense stays 0 on the Intel codec; a single-device pin reports it in
// the pin sense (PD bit 31, ELDV bit 30). Reads only: no device entry is selected.
#define HDMI_PRESENCE(sig, p, d)    ((ULONG)((sig) >> ((p) * 6 + (d) * 2)) & 3)
#define HDMI_SIG_MONITOR            (1ULL << 63)   // HdmiPresenceSig: the ELD's display is attached
C_ASSERT(CSSST_HDMI_MAX_PINS * 6 <= 63);
static ULONG64 HdmiPresence(_In_ PCSSST_DSP Dsp)
{
    ULONG64 sig = 0;
    for (ULONG p = 0; p < Dsp->HdmiNumPins; p++) {
        const ULONG nid = Dsp->HdmiPinNid[p];
        // The device-list length follows the vendor register's DP1.2 bit, which the graphics
        // driver resets around mode-sets and resume (an S3 re-init read 1 entry for the MST
        // pin), so it is re-read on every scan instead of trusting the value from init.
        ULONG devlen = Idisp(Dsp, nid, HDA_VERB_GET_PARAM, HDA_PAR_DEVLIST_LEN);
        Dsp->HdmiPinDevs[p] = (devlen == 0xFFFFFFFF) ? 1 : (UCHAR)((devlen & 0x3F) + 1);
        if (Dsp->HdmiPinDevs[p] > 1) {
            ULONG list = Idisp(Dsp, nid, HDA_VERB_GET_DEVICE_LIST, 0);
            if (list == 0xFFFFFFFF) { continue; }
            for (ULONG d = 0; d < Dsp->HdmiPinDevs[p] && d < 3; d++) {
                sig |= (ULONG64)((list >> (d * 4)) & 3) << (p * 6 + d * 2);
            }
        } else {
            ULONG sense = Idisp(Dsp, nid, HDA_VERB_GET_PIN_SENSE, 0);
            if (sense == 0xFFFFFFFF) { continue; }
            sig |= (ULONG64)(((sense & HDA_PINSENSE_PD) ? 1u : 0u) | ((sense & HDA_PINSENSE_ELDV) ? 2u : 0u))
                   << (p * 6);
        }
    }
    return sig;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
BOOLEAN
CsSstHdmiSense(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    Dsp->HdmiConnected = FALSE;
    if (!Dsp->HdmiCodecReady) { return FALSE; }
    HdmiEnableAll(Dsp);

    // The first present entry is the sink. Its ELD is read with that entry selected; a sink
    // whose ELD is not (yet) valid still counts as connected (stereo PCM needs nothing from it).
    // A sink with an ELD counts only while Windows has that display attached (HdmiMonitorOk,
    // from the watcher): a warm reboot leaves the last display's presence + ELD latched in the
    // display engine, so the codec keeps reporting a TV that was unplugged before the reboot.
    const ULONG64 sig = HdmiPresence(Dsp) | (Dsp->HdmiMonitorOk ? HDMI_SIG_MONITOR : 0);
    Dsp->HdmiPresenceSig = sig;
    BOOLEAN found = FALSE;
    for (ULONG p = 0; p < Dsp->HdmiNumPins && !found; p++) {
        const ULONG nid = Dsp->HdmiPinNid[p];
        for (ULONG d = 0; d < Dsp->HdmiPinDevs[p] && d < 3; d++) {
            const ULONG bits = HDMI_PRESENCE(sig, p, d);
            if (!(bits & 1)) { continue; }
            if (Dsp->HdmiPinDevs[p] > 1) { (VOID)Idisp(Dsp, nid, HDA_VERB_SET_DEVICE_SEL, d); }
            Dsp->HdmiEldSize = 0;
            if (!(bits & 2) || !HdmiReadEld(Dsp, nid)) {
                RtlZeroMemory(Dsp->HdmiEld, sizeof(Dsp->HdmiEld));
                Dsp->HdmiEldSize  = 0;
                Dsp->HdmiConnType = (Dsp->HdmiPinDevs[p] > 1) ? 1 : 0;   // a device list = DP
                Dsp->HdmiSpkAlloc = 1;                                  // FL/FR
            }
            found = TRUE;
            Dsp->HdmiConnected = (Dsp->HdmiEldSize < 20) || Dsp->HdmiMonitorOk;
            Dsp->HdmiActivePin = (UCHAR)nid;
            Dsp->HdmiActiveDev = (UCHAR)d;
            break;
        }
    }

    // HdmiPins: presence signature (low, high dword), pin<<8|dev of the sink (0 = none), sink
    // connected.
    ULONG pins[4] = { (ULONG)sig, (ULONG)(sig >> 32),
                      found ? (((ULONG)Dsp->HdmiActivePin << 8) | Dsp->HdmiActiveDev) : 0,
                      Dsp->HdmiConnected ? 1u : 0u };
    CsSstPublishMemDump(L"HdmiPins", pins, 4);

    // HdmiEld: pin<<8|dev, size, conn type, speaker allocation, then the ELD as dwords.
    if (Dsp->HdmiConnected) {
        ULONG eld[4 + 16] = { ((ULONG)Dsp->HdmiActivePin << 8) | Dsp->HdmiActiveDev,
                              Dsp->HdmiEldSize, Dsp->HdmiConnType, Dsp->HdmiSpkAlloc };
        RtlCopyMemory(&eld[4], Dsp->HdmiEld, min(Dsp->HdmiEldSize, 64UL));
        CsSstPublishMemDump(L"HdmiEld", eld, 4 + 16);
    }
    return Dsp->HdmiConnected;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
BOOLEAN
CsSstHdmiPoll(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp->HdmiCodecReady) { return FALSE; }
    // A display mode-set resets the vendor register; the device lists only mean something in
    // DP1.2 mode, so restore it before reading them.
    HdmiEnableAll(Dsp);
    // Any change counts, including ELD-valid on the same sink (its name may have just arrived)
    // and the display attaching/detaching in Windows.
    if ((HdmiPresence(Dsp) | (Dsp->HdmiMonitorOk ? HDMI_SIG_MONITOR : 0)) == Dsp->HdmiPresenceSig) {
        return FALSE;
    }
    (VOID)CsSstHdmiSense(Dsp);
    return TRUE;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
BOOLEAN
CsSstHdmiEldDisplayId(_In_ PCSSST_DSP Dsp, _Out_writes_(8) PWCHAR Id)
{
    PAGED_CODE();
    Id[0] = 0;
    if (Dsp->HdmiEldSize < 20) { return FALSE; }
    // EDID manufacturer: 3 letters of 5 bits, big-endian ('A' = 1); product code little-endian.
    const UCHAR* e = Dsp->HdmiEld;
    const ULONG mfg = ((ULONG)e[16] << 8) | e[17];
    const ULONG prod = e[18] | ((ULONG)e[19] << 8);
    static const WCHAR hex[] = L"0123456789ABCDEF";
    Id[0] = (WCHAR)(L'@' + ((mfg >> 10) & 0x1F));
    Id[1] = (WCHAR)(L'@' + ((mfg >> 5) & 0x1F));
    Id[2] = (WCHAR)(L'@' + (mfg & 0x1F));
    for (ULONG i = 0; i < 4; i++) { Id[3 + i] = hex[(prod >> ((3 - i) * 4)) & 0xF]; }
    Id[7] = 0;
    return TRUE;
}

// Connection-list index of Cvt in Pin's connection list (Intel: same order for every pin).
static ULONG HdmiMuxIndex(_In_ PCSSST_DSP Dsp, _In_ ULONG Pin, _In_ ULONG Cvt)
{
    ULONG len = Idisp(Dsp, Pin, HDA_VERB_GET_PARAM, HDA_PAR_CONNLIST_LEN) & 0x7F;
    for (ULONG i = 0; i < len && i < 16; i += 4) {
        ULONG list = Idisp(Dsp, Pin, HDA_VERB_GET_CONN_LIST, i);   // 4 short-form entries
        for (ULONG j = 0; j < 4 && i + j < len; j++) {
            if (((list >> (j * 8)) & 0x7F) == Cvt) { return i + j; }
        }
    }
    return 0;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS
CsSstHdmiCodecStreamSetup(_In_ PCSSST_DSP Dsp, _In_ ULONG StreamTag, _In_ USHORT HdaFormat)
{
    PAGED_CODE();
    if (!Dsp->HdmiCodecReady || !Dsp->HdmiConnected) { return STATUS_DEVICE_NOT_CONNECTED; }
    const ULONG pin = Dsp->HdmiActivePin;
    const ULONG dev = Dsp->HdmiActiveDev;
    const ULONG cvt = Dsp->HdmiCvtNid[0];
    const ULONG vendor0 = Idisp(Dsp, Dsp->HdmiVendorNid, INTEL_GET_VENDOR_VERB, 0);
    HdmiEnableAll(Dsp);
    const ULONG mux = HdmiMuxIndex(Dsp, pin, cvt);

    // Converter and pin to D0 (converters can stay in D3 after boot - Linux haswell_verify_D0).
    (VOID)Idisp(Dsp, cvt, HDA_VERB_SET_POWER, 0);
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_POWER, 0);

    // Pin: device entry, converter, output enabled (native PCM, not HBR), amp unmuted.
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_DEVICE_SEL, dev);
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_CONN_SEL, mux);
    ULONG pinctl = Idisp(Dsp, pin, HDA_VERB_GET_PIN_CTL, 0) & 0xFF;
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_PIN_CTL, (pinctl & ~HDA_PINCTL_EPT) | HDA_PINCTL_OUT_EN);
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_AMP, HDA_AMP_OUT_UNMUTE);

    // Stereo: 2 converter channels, channel n -> slot n, the other slots unused (0xF).
    (VOID)Idisp(Dsp, cvt, HDA_VERB_SET_CVT_CHCNT, 1);
    for (ULONG slot = 0; slot < 8; slot++) {
        ULONG ch = (slot < 2) ? slot : 0xF;
        (VOID)Idisp(Dsp, pin, HDA_VERB_SET_CHAN_SLOT, (ch << 4) | slot);
    }

    // Audio infoframe (2ch, CA 0): HDMI layout {0x84, 0x01, 0x0A, checksum, CC, ...} or the
    // DisplayPort SDP layout {0x84, 0x1B, 0x11 << 2, CC, ...}; 9 bytes either way.
    UCHAR ai[9] = { 0 };
    if (Dsp->HdmiConnType == 1) {
        ai[0] = 0x84; ai[1] = 0x1B; ai[2] = 0x11 << 2; ai[3] = 2 - 1;
    } else {
        ai[0] = 0x84; ai[1] = 0x01; ai[2] = 0x0A; ai[4] = 2 - 1;
        UCHAR sum = 0;
        for (ULONG i = 0; i < sizeof(ai); i++) { sum = (UCHAR)(sum + ai[i]); }
        ai[3] = (UCHAR)(0x100 - sum);
    }
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_DIP_INDEX, 0);
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_DIP_XMIT, HDA_DIPXMIT_DISABLE);
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_DIP_INDEX, 0);
    for (ULONG i = 0; i < sizeof(ai); i++) { (VOID)Idisp(Dsp, pin, HDA_VERB_SET_DIP_DATA, ai[i]); }
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_DIP_INDEX, 0);
    (VOID)Idisp(Dsp, pin, HDA_VERB_SET_DIP_XMIT, HDA_DIPXMIT_BEST);

    // Converter: keep the digital-converter-3 bits but clear the IEC coding type (PCM), then
    // stream tag (channel 0) and format.
    ULONG digi = Idisp(Dsp, cvt, HDA_VERB_GET_DIGI1, 0);
    (VOID)Idisp(Dsp, cvt, HDA_VERB_SET_DIGI3, ((digi >> 16) & 0xFF) & ~HDA_DIG3_ICT);
    (VOID)Idisp(Dsp, cvt, HDA_VERB_SET_STREAM, (StreamTag & 0xF) << 4);
    (VOID)Idisp(Dsp, cvt, HDA_VERB_SET_FORMAT, HdaFormat);
    Dsp->HdmiStreamCvt = (UCHAR)cvt;

    // HdmiCodecStream: device select read back<<16 | pin<<8 | dev, cvt|mux, stream id, format,
    // pin connection select read back, vendor register before | after<<16.
    ULONG cs[6] = { ((Idisp(Dsp, pin, 0xF35, 0) & 0xFF) << 16) | (pin << 8) | dev, (cvt << 8) | mux,
                    Idisp(Dsp, cvt, 0xF06, 0), Idisp(Dsp, cvt, 0xA00, 0),
                    Idisp(Dsp, pin, HDA_VERB_GET_CONN_SEL, 0),
                    (vendor0 & 0xFFFF) | (Idisp(Dsp, Dsp->HdmiVendorNid, INTEL_GET_VENDOR_VERB, 0) << 16) };
    CsSstPublishMemDump(L"HdmiCodecStream", cs, 6);
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstHdmiCodecDump(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (!Dsp->HdmiCodecReady) { return; }
    // HdmiDump: vendor reg, then per pin: devlist len, device list (F36), device select (F35),
    // and per device entry d (after select d, up to 3): F35, conn sel, pin sense, DIP xmit, pin
    // ctl; then per converter: stream, format, power, digi1, channel count. The diag publisher
    // takes at most 100 values: the converters' 20 are reserved first.
    ULONG v[100] = { 0 };
    ULONG n = 0;
    v[n++] = Idisp(Dsp, Dsp->HdmiVendorNid, INTEL_GET_VENDOR_VERB, 0);
    for (ULONG p = 0; p < Dsp->HdmiNumPins && n + 18 <= 100 - 20; p++) {
        ULONG pin = Dsp->HdmiPinNid[p];
        v[n++] = (pin << 24) | (Idisp(Dsp, pin, HDA_VERB_GET_PARAM, HDA_PAR_DEVLIST_LEN) & 0xFFFF);
        v[n++] = Idisp(Dsp, pin, 0xF36, 0);
        v[n++] = Idisp(Dsp, pin, 0xF35, 0);
        for (ULONG d = 0; d < Dsp->HdmiPinDevs[p] && d < 3; d++) {
            (VOID)Idisp(Dsp, pin, HDA_VERB_SET_DEVICE_SEL, d);
            v[n++] = Idisp(Dsp, pin, 0xF35, 0);
            v[n++] = Idisp(Dsp, pin, HDA_VERB_GET_CONN_SEL, 0);
            v[n++] = Idisp(Dsp, pin, HDA_VERB_GET_PIN_SENSE, 0);
            v[n++] = Idisp(Dsp, pin, 0xF32, 0);
            v[n++] = (Idisp(Dsp, pin, HDA_VERB_GET_PIN_CTL, 0) & 0xFF) |
                     ((Idisp(Dsp, pin, 0xB00, 0xA000) & 0xFF) << 8) |     // amp out L
                     ((Idisp(Dsp, pin, 0xB00, 0x8000) & 0xFF) << 16);     // amp out R
        }
    }
    for (ULONG c = 0; c < Dsp->HdmiNumCvts && n + 5 <= 100; c++) {
        ULONG cvt = Dsp->HdmiCvtNid[c];
        v[n++] = (cvt << 24) | (Idisp(Dsp, cvt, 0xF06, 0) & 0xFFFF);
        v[n++] = Idisp(Dsp, cvt, 0xA00, 0);
        v[n++] = Idisp(Dsp, cvt, HDA_VERB_GET_POWER, 0);
        v[n++] = Idisp(Dsp, cvt, HDA_VERB_GET_DIGI1, 0);
        v[n++] = Idisp(Dsp, cvt, 0xF2D, 0);
    }
    CsSstPublishMemDump(L"HdmiDump", v, n);
    if (Dsp->HdmiConnected) {   // the dump walked the device entries: restore the active one
        (VOID)Idisp(Dsp, Dsp->HdmiActivePin, HDA_VERB_SET_DEVICE_SEL, Dsp->HdmiActiveDev);
    }
}

_IRQL_requires_max_(PASSIVE_LEVEL)
VOID
CsSstHdmiCodecStreamCleanup(_In_ PCSSST_DSP Dsp)
{
    PAGED_CODE();
    if (Dsp->HdmiStreamCvt) {
        (VOID)Idisp(Dsp, Dsp->HdmiStreamCvt, HDA_VERB_SET_STREAM, 0);
        Dsp->HdmiStreamCvt = 0;
    }
}
