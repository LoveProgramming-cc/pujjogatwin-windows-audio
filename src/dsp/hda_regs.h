/*++
    dsp/hda_regs.h - Intel HD-Audio controller register map (PCI BAR0).

    Standard HD-Audio controller registers, the output-stream descriptor layout,
    and the "SPB" (software-position-based) extended capability. These are public
    hardware facts transcribed from the HD-Audio specification and the Linux
    kernel's register headers as a *specification*:
      include/sound/hda_register.h   (AZX_REG_* offsets, capability layout)
      sound/hda/hdac_stream.c        (stream descriptor / DSP-loader programming)
      sound/hda/hdac_controller.c    (GCTL link reset, capability parsing)
    No GPL code is copied; only the documented register layout is used.

    IMPORTANT: every offset here is relative to the **HDA controller BAR (PCI
    BAR0)** base - distinct from the DSP BAR (BAR4) offsets in cavs_regs.h. On
    cAVS 1.8 (Comet Lake) the base-firmware code loader runs on a real HDA output
    DMA stream here, not on the dedicated DSP-BAR CL-DMA used by cAVS 1.5.
--*/
#ifndef _CSSST_HDA_REGS_H_
#define _CSSST_HDA_REGS_H_

// --- Global controller registers (BAR0) ------------------------------------
#define HDA_REG_GCAP            0x00        // Global capabilities (16-bit)
#define HDA_REG_GCTL            0x08        // Global control (32-bit)
#define HDA_REG_WAKEEN          0x0C
#define HDA_REG_STATESTS        0x0E
#define HDA_REG_INTCTL          0x20
#define HDA_REG_LLCH            0x14        // Linked-list capability header ptr

#define HDA_GCTL_RESET          (1u << 0)   // controller out of reset when set

// GCAP fields: number of input / output / bidirectional stream descriptors.
#define HDA_GCAP_ISS(g)         (((g) >> 8)  & 0xF)
#define HDA_GCAP_OSS(g)         (((g) >> 12) & 0xF)
#define HDA_GCAP_BSS(g)         (((g) >> 3)  & 0x1F)

// --- Stream descriptor block (base = 0x80 + globalIndex * 0x20) -------------
#define HDA_SD_BASE             0x80
#define HDA_SD_INTERVAL         0x20
#define HDA_SD_CTL              0x00        // 24-bit control (+ status byte at 0x03)
#define HDA_SD_STS              0x03
#define HDA_SD_LPIB             0x04        // link position in buffer
#define HDA_SD_CBL              0x08        // cyclic buffer length (bytes)
#define HDA_SD_LVI              0x0C        // last valid BDL index
#define HDA_SD_FORMAT           0x12        // stream format (16-bit)
#define HDA_SD_BDLPL            0x18        // BDL pointer low (128-byte aligned)
#define HDA_SD_BDLPU            0x1C        // BDL pointer high

#define HDA_SD_CTL_SRST         (1u << 0)   // stream reset
#define HDA_SD_CTL_RUN          (1u << 1)   // DMA run
#define HDA_SD_CTL_IOCE         (1u << 2)   // interrupt-on-completion enable
#define HDA_SD_CTL_STREAM_SHIFT 20
#define HDA_SD_CTL_STREAM_MASK  (0xFu << HDA_SD_CTL_STREAM_SHIFT)
#define HDA_SD_CTL_STREAM(tag)  (((ULONG)(tag) << HDA_SD_CTL_STREAM_SHIFT) & HDA_SD_CTL_STREAM_MASK)

#define HDA_SD_STS_BCIS         (1u << 2)   // buffer completion int status
#define HDA_SD_STS_FIFOE        (1u << 3)
#define HDA_SD_STS_DESE         (1u << 4)
// write-1-to-clear status bits
#define HDA_SD_STS_ACK          (HDA_SD_STS_BCIS | HDA_SD_STS_FIFOE | HDA_SD_STS_DESE)

// Base-firmware code-load stream format (verified value used by the Linux
// AVS/skylake DSP loader: ctx->dsp_ops.prepare(dev, 0x40, ...)).
#define HDA_CL_STREAM_FORMAT    0x40

// --- Immediate command interface (codec verbs without CORB/RIRB DMA) --------
#define HDA_REG_IC              0x60        // immediate command output (verb)
#define HDA_REG_IR              0x64        // immediate response input
#define HDA_REG_IRS             0x68        // immediate command status (16-bit)
#define HDA_IRS_BUSY            (1u << 0)   // ICB: command in flight
#define HDA_IRS_VALID           (1u << 1)   // IRV: response valid (write-1-to-clear)

// Codec verb: codec address [31:28], node id [26:20], verb + payload [19:0].
#define HDA_VERB(cad, nid, verb, payload) \
    (((ULONG)(cad) << 28) | ((ULONG)(nid) << 20) | ((ULONG)(verb) << 8) | (ULONG)(payload))

// --- Extended-capability header (walked from LLCH) -------------------------
#define HDA_CAP_HDR_ID(h)       (((h) >> 16) & 0xFFF)
#define HDA_CAP_HDR_NEXT(h)     ((h) & 0xFFFF)
#define HDA_SPB_CAP_ID          0x4         // software-position-based capability
#define HDA_PP_CAP_ID           0x3         // processing-pipe capability
#define HDA_ML_CAP_ID           0x2         // multi-link capability

// --- Multi-link capability block (base = discovered ML cap offset) ----------
// One 0x40-byte block per link; link 0 is the HD-Audio link carrying the
// display-audio (iDisp) codec on cAVS.
#define HDA_ML_MLCD             0x04        // link count - 1 in [3:0]
#define HDA_ML_LINK(i)          (0x40 + (i) * 0x40)
#define HDA_ML_LCAP             0x00
#define HDA_ML_LCTL             0x04
#define HDA_ML_LCTL_SPA         (1u << 16)  // set power active
#define HDA_ML_LCTL_CPA         (1u << 23)  // current power active
#define HDA_ML_LOSIDV           0x08        // output stream ids valid on this link (16-bit)

// --- PP (processing pipe) capability block (base = discovered PP cap offset) -
// A host output stream only reaches the DSP (rather than the external HD-Audio
// link) when global processing is enabled and the stream's PROCEN bit is set.
#define HDA_PP_PPCTL            0x04
#define HDA_PP_PPCTL_PIE        (1u << 31)  // processing interrupt enable
#define HDA_PP_PPCTL_GPROCEN    (1u << 30)  // global processing enable
#define HDA_PP_PPCTL_PROCEN(i)  (1u << (i)) // route stream i to the DSP pipe
// Link-side DMA ("PPLC") of stream i: PP + 0x10 + 0x10 * num_streams + 0x10 * i. With PROCEN
// set the host DMA feeds the DSP and this link DMA carries the DSP's HDA DAI output to the link.
#define HDA_PPLC_BASE           0x10
#define HDA_PPLC_INTERVAL       0x10
#define HDA_PPLC_CTL            0x00        // [23:20] stream tag, bit1 RUN, bit0 STRST
#define HDA_PPLC_CTL_STRST      (1u << 0)
#define HDA_PPLC_CTL_RUN        (1u << 1)
#define HDA_PPLC_FMT            0x04        // link stream format (16-bit, SD FORMAT layout)

// --- SPB capability block (base = discovered SPB cap offset) ---------------
#define HDA_SPB_SPBFCH          0x00
#define HDA_SPB_SPBFCCTL        0x04        // per-stream SPIB enable bitmask
#define HDA_SPB_REGBASE         0x08        // first per-stream SPIB register
#define HDA_SPB_INTERVAL        0x08        // per-stream stride
#define HDA_SPB_SPIB            0x00        // SPIB within the per-stream block
#define HDA_SPB_MAXFIFO         0x04

// BDL pointer low must be 128-byte aligned (low 7 bits reserved).
#define HDA_BDLPL_ALIGN(x)      ((ULONG)((x) & 0xFFFFFF80u))

#endif // _CSSST_HDA_REGS_H_
