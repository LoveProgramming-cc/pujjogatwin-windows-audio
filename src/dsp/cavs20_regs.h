/*++
    dsp/cavs20_regs.h - Intel cAVS 2.0 (Tiger Lake-LP) DSP register map.

    Hardware facts transcribed from the public Linux kernel / SOF as a
    specification (no GPL code copied, only documented register layout):
      sound/soc/sof/intel/tgl.c           (TGL chip_info, reuses the CNL IPC ops)
      sound/soc/sof/intel/cnl.c / cnl.h   (HIPC register block, purge boot)
      sound/soc/sof/intel/hda.c           (HDA-stream firmware loader - shared)
      sound/soc/intel/avs/registers.h     (ADSP/HIPC offsets)

    The Tiger Lake SOF stack
    drives the DSP through the SAME CNL/cAVS-1.8 host<->DSP IPC path and HDA
    output-stream "purge boot" firmware loader the Comet Lake driver already
    implements (src/dsp/cavs18_regs.h + hda_stream.cpp). TGL is a chip variant of
    that family, not a new transport, so the cAVS 2.0 path reuses the cAVS 1.8 code.

    This header defines the cAVS 2.0 constants as the cAVS-1.8 layout plus the
    TGL differences.

    All offsets below are relative to the DSP BAR (PCI BAR4) base.
--*/
#ifndef _CSSST_CAVS20_REGS_H_
#define _CSSST_CAVS20_REGS_H_

#include "cavs18_regs.h"

// --- host<->DSP IPC register block -----------------------------------------
// Tiger Lake reuses the CNL HIPC block at BAR4 + 0xC0 (SOF tgl.c selects the
// cnl IPC ops). Same Td*/Id* request/ack/data layout as cAVS 1.8. Alias the
// verified cAVS-1.8 definitions so the shared IPC transport is reused as-is.
#define CAVS20_IPC_BASE         CAVS18_IPC_BASE
#define CAVS20_REG_HIPCTDR      CAVS18_REG_HIPCTDR
#define CAVS20_REG_HIPCTDA      CAVS18_REG_HIPCTDA
#define CAVS20_REG_HIPCTDD      CAVS18_REG_HIPCTDD
#define CAVS20_REG_HIPCIDR      CAVS18_REG_HIPCIDR
#define CAVS20_REG_HIPCIDA      CAVS18_REG_HIPCIDA
#define CAVS20_REG_HIPCIDD      CAVS18_REG_HIPCIDD
#define CAVS20_REG_HIPCCTL      CAVS18_REG_HIPCCTL

#define CAVS20_HIPCTDR_BUSY     CAVS18_HIPCTDR_BUSY
#define CAVS20_HIPCTDA_DONE     CAVS18_HIPCTDA_DONE
#define CAVS20_HIPCIDR_BUSY     CAVS18_HIPCIDR_BUSY
#define CAVS20_HIPCIDA_DONE     CAVS18_HIPCIDA_DONE

// --- purge boot request ----------------------------------------------------
// Same CNL "purge + pull firmware from an HDA output DMA stream" boot request;
// the stream id is encoded in the high bits exactly as on cAVS 1.8.
// Verified on TGL hardware: the boot ROM accepts the identical purge opcode.
#define CAVS20_PURGE_REQUEST(dmaId)  CAVS18_PURGE_REQUEST(dmaId)

// --- firmware boot status window -------------------------------------------
// TGL keeps the APL/CNL-style SRAM status window base (0x80000) and the SOF
// uplink mailbox one page in (0x81000). FW/ROM status codes are the same family.
#define CAVS20_SRAM0_BASE          CAVS18_SRAM0_BASE      // 0x80000
#define CAVS20_SRAM_WINDOW_SZ      CAVS18_SRAM_WINDOW_SZ  // 0x20000
#define CAVS20_SOF_DSP_MBOX_OFFSET CAVS18_SOF_DSP_MBOX_OFFSET
#define CAVS20_FW_STS_MASK         CAVS18_FW_STS_MASK
#define CAVS20_FW_ROM_INIT         CAVS18_FW_ROM_INIT
#define CAVS20_FW_INIT             CAVS18_FW_INIT

// --- DSP cores -------------------------------------------------------------
// Tiger Lake-LP exposes 2 DSP cores (matches the topology: core 1 runs the DMIC
// copier). ADSPCS power-up bit layout is unchanged from cAVS 1.5/1.8 (cavs_regs.h).
#define CAVS20_NUM_CORES           2

// --- timeouts --------------------------------------------------------------
#define CAVS20_PURGE_TIMEOUT_MS    CAVS18_PURGE_TIMEOUT_MS
#define CAVS20_ROM_INIT_TIMEOUT_MS CAVS18_ROM_INIT_TIMEOUT_MS
#define CAVS20_BASEFW_TIMEOUT_MS   CAVS18_BASEFW_TIMEOUT_MS

#endif // _CSSST_CAVS20_REGS_H_
