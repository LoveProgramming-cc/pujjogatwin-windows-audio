/*++
    dsp/cavs_regs.h - Intel cAVS 1.5 (SKL/KBL/APL) DSP register map.

    The cAVS 1.5 backend is the ORIGINAL REFERENCE IMPLEMENTATION, SUPERSEDED (not
    bound by any INF, not validated). The ADSPCS core power-control values here are
    still used by the shared power-up/power-down code on Comet Lake and Tiger Lake.

    These are hardware facts (offsets/bit positions), transcribed from the public
    Linux kernel headers as a specification:
      sound/soc/intel/skylake/skl-sst-dsp.h  (ADSPCS bit layout, power-up)
      sound/soc/intel/avs/registers.h        (ADSP/IPC/SRAM offsets, BAR layout)
    No GPL code is copied; only the documented register layout is used.

    IMPORTANT: all offsets below are relative to the **DSP BAR (PCI BAR4)** base,
    not BAR0 (BAR0 is the HD-Audio controller register set).
--*/
#ifndef _CSSST_CAVS_REGS_H_
#define _CSSST_CAVS_REGS_H_

// --- ADSP general registers (offset from DSP BAR base) ---------------------
#define CAVS_ADSP_GEN_BASE        0x0
#define CAVS_REG_ADSPCS           (CAVS_ADSP_GEN_BASE + 0x04)  // Control & Status
#define CAVS_REG_ADSPIC           (CAVS_ADSP_GEN_BASE + 0x08)  // Interrupt Control
#define CAVS_REG_ADSPIS           (CAVS_ADSP_GEN_BASE + 0x0C)  // Interrupt Status

#define CAVS_ADSPIC_IPC           (1u << 0)
#define CAVS_ADSPIC_CLDMA         (1u << 1)
#define CAVS_ADSPIS_IPC           (1u << 0)
#define CAVS_ADSPIS_CLDMA         (1u << 1)

// --- ADSPCS bit fields (per-core mask, one bit per core) -------------------
#define CAVS_ADSPCS_CRST_SHIFT    0    // core reset
#define CAVS_ADSPCS_CSTALL_SHIFT  8    // core stall (run = cleared)
#define CAVS_ADSPCS_SPA_SHIFT     16   // set power active (request)
#define CAVS_ADSPCS_CPA_SHIFT     24   // current power active (status)
#define CAVS_ADSPCS_CRST(cm)      ((ULONG)(cm) << CAVS_ADSPCS_CRST_SHIFT)
#define CAVS_ADSPCS_CSTALL(cm)    ((ULONG)(cm) << CAVS_ADSPCS_CSTALL_SHIFT)
#define CAVS_ADSPCS_SPA(cm)       ((ULONG)(cm) << CAVS_ADSPCS_SPA_SHIFT)
#define CAVS_ADSPCS_CPA(cm)       ((ULONG)(cm) << CAVS_ADSPCS_CPA_SHIFT)

#define CAVS_DSP_CORE0_MASK       (1u << 0)

// --- Host IPC registers (offset from DSP BAR base) -------------------------
#define CAVS_ADSP_IPC_BASE        0x40
#define CAVS_REG_HIPCT            (CAVS_ADSP_IPC_BASE + 0x00)  // target (DSP->host)
#define CAVS_REG_HIPCTE           (CAVS_ADSP_IPC_BASE + 0x04)
#define CAVS_REG_HIPCI            (CAVS_ADSP_IPC_BASE + 0x08)  // initiator (host->DSP)
#define CAVS_REG_HIPCIE           (CAVS_ADSP_IPC_BASE + 0x0C)
#define CAVS_REG_HIPCCTL          (CAVS_ADSP_IPC_BASE + 0x10)

#define CAVS_HIPCI_BUSY           (1u << 31)
#define CAVS_HIPCIE_DONE          (1u << 30)
#define CAVS_HIPCT_BUSY           (1u << 31)

// --- SRAM windows (offset from DSP BAR base; per-platform) -----------------
// window 0 = FW status / uplink (DSP->host), window 1 = downlink (host->DSP)
#define CAVS_SKL_SRAM_BASE        0x8000
#define CAVS_SKL_SRAM_WINDOW_SZ   0x2000
#define CAVS_APL_SRAM_BASE        0x80000
#define CAVS_APL_SRAM_WINDOW_SZ   0x20000

// --- power-up timeouts (microseconds) --------------------------------------
#define CAVS_PU_TIMEOUT_US        50000
#define CAVS_RESET_TIMEOUT_US     50000

// --- HIPC control (interrupt enables) --------------------------------------
#define CAVS_HIPCCTL_IPCTBIE      (1u << 0)   // target (DSP->host) busy int
#define CAVS_HIPCCTL_IPCIDIE      (1u << 1)   // initiator done int

// --- Firmware boot status (read at DSP BAR + platform SRAM base) ------------
// FW status reg = SramBase + 0 ; error code = SramBase + 4
#define CAVS_FW_STS_MASK          0xF
#define CAVS_FW_STS_FW_INIT       0x1   // ROM initialized, ready for firmware
#define CAVS_FW_STS_RFW_START     0xF   // base firmware running
#define CAVS_ROM_INIT_TIMEOUT_MS  1000
#define CAVS_BASEFW_TIMEOUT_MS    300

// --- extended-manifest header ("$AE1"), stripped before transfer -----------
#define CAVS_EXT_MANIFEST_MAGIC   0x31454124

// --- Code-Loader DMA (CL-DMA) stream, offsets from DSP BAR base -------------
#define CAVS_HDA_CL_BASE          0x80
#define CAVS_REG_CL_SD_CTL        (CAVS_HDA_CL_BASE + 0x00)  // 32-bit (CTL+STS)
#define CAVS_REG_CL_SD_CBL        (CAVS_HDA_CL_BASE + 0x08)  // cyclic buffer length
#define CAVS_REG_CL_SD_LVI        (CAVS_HDA_CL_BASE + 0x0C)  // last valid index
#define CAVS_REG_CL_SD_BDLPL      (CAVS_HDA_CL_BASE + 0x18)  // BDL ptr low
#define CAVS_REG_CL_SD_BDLPU      (CAVS_HDA_CL_BASE + 0x1C)  // BDL ptr high
#define CAVS_REG_CL_SPBFCCTL      (CAVS_HDA_CL_BASE + 0x24)  // SPB FIFO control
#define CAVS_REG_CL_SPIB          (CAVS_HDA_CL_BASE + 0x28)  // software position

#define CAVS_CL_SD_CTL_SRST       (1u << 0)
#define CAVS_CL_SD_CTL_RUN        (1u << 1)
#define CAVS_CL_SD_CTL_IOCE       (1u << 2)
#define CAVS_CL_SD_CTL_FEIE       (1u << 3)
#define CAVS_CL_SD_CTL_DEIE       (1u << 4)
#define CAVS_CL_SD_CTL_STRM_SHIFT 20
#define CAVS_CL_STREAM_NUMBER     1
#define CAVS_CL_SD_CTL_STRM(n)    (((ULONG)(n) << CAVS_CL_SD_CTL_STRM_SHIFT) & (0xFu << CAVS_CL_SD_CTL_STRM_SHIFT))
#define CAVS_CL_SPBFCCTL_SPIBE    (1u << 0)
// BDL pointer low must be 128-byte aligned (bits 6..0 are reserved/flags).
#define CAVS_BDLPL_ALIGN(x)       ((ULONG)((x) & 0xFFFFFF80u))

#endif // _CSSST_CAVS_REGS_H_
