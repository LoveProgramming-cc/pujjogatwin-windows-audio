/*++
    dsp/cavs18_regs.h - Intel cAVS 1.8 (Cannon Lake / Comet Lake, CNL family)
    DSP register deltas versus cAVS 1.5.

    Hardware facts transcribed from the public Linux kernel as a specification:
      sound/soc/intel/avs/registers.h        (CNL IPC register block @ 0xC0)
      sound/soc/intel/skylake/cnl-sst.c      (purge boot, ROM/FW status codes)
    No GPL code is copied; only the documented register layout is used.

    The ADSPCS power-up bit layout (cavs_regs.h) is unchanged from cAVS 1.5. What
    differs on cAVS 1.8:
      - a new host<->DSP IPC register block at BAR4 + 0xC0 (HIPCTxx / HIPCIxx),
      - the base firmware is loaded over a real HD-Audio output DMA stream (BAR0)
        after a "purge" boot request, instead of the dedicated DSP-BAR CL-DMA,
      - the FW status window sits at the APL-style SRAM base (0x80000),
      - the ROM/base-firmware status codes differ (ROM_INIT=0x1, FW_INIT=0x5).

    All offsets below are relative to the DSP BAR (PCI BAR4) base.
--*/
#ifndef _CSSST_CAVS18_REGS_H_
#define _CSSST_CAVS18_REGS_H_

// --- CNL host IPC register block (BAR4 + 0xC0) -----------------------------
// Td* = DSP->host (target downlink); Id* = host->DSP (initiator downlink).
#define CAVS18_IPC_BASE         0xC0
#define CAVS18_REG_HIPCTDR      (CAVS18_IPC_BASE + 0x00)  // DSP->host request
#define CAVS18_REG_HIPCTDA      (CAVS18_IPC_BASE + 0x04)  // DSP->host ack
#define CAVS18_REG_HIPCTDD      (CAVS18_IPC_BASE + 0x08)  // DSP->host data
#define CAVS18_REG_HIPCIDR      (CAVS18_IPC_BASE + 0x10)  // host->DSP request
#define CAVS18_REG_HIPCIDA      (CAVS18_IPC_BASE + 0x14)  // host->DSP ack
#define CAVS18_REG_HIPCIDD      (CAVS18_IPC_BASE + 0x18)  // host->DSP data
#define CAVS18_REG_HIPCCTL      (CAVS18_IPC_BASE + 0x28)

#define CAVS18_HIPCTDR_BUSY     (1u << 31)
#define CAVS18_HIPCTDA_DONE     (1u << 31)
#define CAVS18_HIPCIDR_BUSY     (1u << 31)
#define CAVS18_HIPCIDA_DONE     (1u << 31)
#define CAVS18_HIPCTDR_MSG_MASK 0x7FFFFFFF   // message bits (DSP->host), excl. BUSY
#define CAVS18_HIPCIDR_MSG_MASK 0x7FFFFFFF   // message bits (host->DSP), excl. BUSY

// SOF firmware signals an unrecoverable error by posting this magic in HIPCTDR.
#define CAVS_SOF_IPC_PANIC_MAGIC      0x32353432
#define CAVS_SOF_IPC_PANIC_MAGIC_MASK 0xFFFFFFF0

// --- purge boot request (written to HIPCIDR with BUSY) ---------------------
// Tells the boot ROM to purge and then pull firmware from the HD-Audio output
// DMA stream whose id is encoded in the high bits.
#define CAVS18_IPC_PURGE        0x01004000
#define CAVS18_ROM_CTRL_DMA_SHIFT 9
#define CAVS18_PURGE_REQUEST(dmaId) \
    (CAVS18_HIPCIDR_BUSY | (CAVS18_IPC_PURGE | ((ULONG)(dmaId) << CAVS18_ROM_CTRL_DMA_SHIFT)))

// SOF firmware uses its own extended-manifest wrapper ("XMan") instead of the
// AVS "$AE1"; both have {magic@0, total_len@4} and strip down to the signed
// "$CPD" CSE image the boot ROM validates.
#define CAVS_SOF_EXT_MANIFEST_MAGIC 0x6E614D58   // "XMan"

// --- firmware boot status (read at DSP BAR + SRAM0 base) -------------------
#define CAVS18_SRAM0_BASE       0x80000     // FW status window (== APL SRAM base)
#define CAVS18_SRAM_WINDOW_SZ   0x20000
#define CAVS18_FW_STS_MASK      0xF
#define CAVS18_FW_ROM_INIT      0x1         // boot ROM initialized, ready for fw
#define CAVS18_FW_INIT          0x5         // base firmware up and running

// SOF DSP->host mailbox (outbox): SRAM window 0 starts at SRAM0 (0x80000); the
// first page holds FW status registers, and the uplink mailbox - where the SOF
// firmware writes its fw_ready struct - is at window0 + 0x1000. Offset from BAR4.
#define CAVS18_SOF_DSP_MBOX_OFFSET  0x81000

// --- timeouts --------------------------------------------------------------
#define CAVS18_PURGE_TIMEOUT_MS 300
#define CAVS18_ROM_INIT_TIMEOUT_MS 300
#define CAVS18_BASEFW_TIMEOUT_MS   3000

#endif // _CSSST_CAVS18_REGS_H_
