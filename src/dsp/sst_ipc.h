/*++
    dsp/sst_ipc.h - cAVS 1.5 host<->DSP IPC.

    Interrupt hookup shared by all platforms; the message transport is the
    ORIGINAL REFERENCE IMPLEMENTATION for cAVS 1.5, SUPERSEDED (see sst_ipc.cpp).

    Transcribed from the public Linux skl-sst-ipc as a specification (register
    protocol + header bit layout); no GPL code copied.

    Transport (per the HIPC registers in cavs_regs.h):
      host->DSP : write HIPCIE (extension), then HIPCI (primary | BUSY).
                  DSP consumes, raises HIPCIE DONE; host acks DONE (W1C).
      DSP->host : DSP raises HIPCT BUSY with primary/HIPCTE extension; host
                  reads it, dispatches (reply vs notification), acks BUSY (W1C).
--*/
#ifndef _CSSST_IPC_H_
#define _CSSST_IPC_H_

#include "sst_dsp.h"

EXTERN_C_START

// --- IPC header (32-bit "primary"; "extension" is a second 32-bit word) -----
#define CAVS_IPC_GLB_TYPE_SHIFT      24
#define CAVS_IPC_GLB_TYPE_MASK       (0xFu << CAVS_IPC_GLB_TYPE_SHIFT)
#define CAVS_IPC_MSG_TARGET_SHIFT    30   // 0 = fw-gen msg, 1 = module msg
#define CAVS_IPC_MSG_DIR_SHIFT       29   // 0 = request, 1 = reply/notify

// DSP->host decode
#define CAVS_IPC_NOTIFY_RSP_SHIFT    29   // 1 = reply, 0 = notification
#define CAVS_IPC_NOTIFY_TYPE_SHIFT   16
#define CAVS_IPC_NOTIFY_TYPE_MASK    0xFF
#define CAVS_IPC_NOTIFY_FW_READY     8    // enum skl_ipc_notification_type
#define CAVS_IPC_NOTIFY_PHRASE_DET   4

#define CAVS_IPC_BOOT_TIMEOUT_MS     3000
#define CAVS_IPC_MSG_TIMEOUT_MS      3000

typedef struct _CSSST_IPC_MSG {
    ULONG Primary;
    ULONG Extension;
} CSSST_IPC_MSG, *PCSSST_IPC_MSG;

// Wait (poll) for the DSP's FW_READY notification after firmware boot, acking
// any DSP->host messages seen. PASSIVE_LEVEL.
NTSTATUS CsSstIpcWaitFwReady(_In_ PCSSST_DSP Dsp, _In_ ULONG TimeoutMs);

// Send one host->DSP message and wait for the DONE handshake. For later phases
// (pipeline/module messages); not exercised by base-firmware boot. PASSIVE_LEVEL.
NTSTATUS CsSstIpcSend(_In_ PCSSST_DSP Dsp, _In_ ULONG Primary, _In_ ULONG Extension,
                      _In_ ULONG TimeoutMs);

// As CsSstIpcSend, but first copies a payload (<= mailbox size) into the DSP
// downlink mailbox (SRAM window 1). Used by init-instance / large-config.
NTSTATUS CsSstIpcSendData(_In_ PCSSST_DSP Dsp, _In_ ULONG Primary, _In_ ULONG Extension,
                          _In_reads_bytes_opt_(Size) const VOID* Data, _In_ ULONG Size,
                          _In_ ULONG TimeoutMs);

// Max payload per message (DSP downlink window 1 usable size).
#define CAVS_MAILBOX_MAX_SIZE  0x1000

// Non-blocking: if a DSP->host message is pending, read + ack it. Returns TRUE if
// one was handled; fills OutMsg with the raw header. Safe at <= DISPATCH_LEVEL.
BOOLEAN CsSstIpcPumpPending(_In_ PCSSST_DSP Dsp, _Out_opt_ PCSSST_IPC_MSG OutMsg);

// Interrupt-driven IPC: connect a PortCls ISR to the device's interrupt resource.
// Returns STATUS_NOT_FOUND if there is no interrupt (then stay poll-based).
NTSTATUS CsSstIpcConnectInterrupt(_In_ PCSSST_DSP Dsp, _In_ PRESOURCELIST ResourceList);
VOID     CsSstIpcDisconnectInterrupt(_In_ PCSSST_DSP Dsp);

// Wait on the ISR-signaled FW_READY event (used when InterruptActive). PASSIVE_LEVEL.
NTSTATUS CsSstIpcWaitFwReadyEvent(_In_ PCSSST_DSP Dsp, _In_ ULONG TimeoutMs);

EXTERN_C_END

#endif // _CSSST_IPC_H_
