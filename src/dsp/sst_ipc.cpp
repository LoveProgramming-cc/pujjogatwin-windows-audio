/*++
    dsp/sst_ipc.cpp - cAVS 1.5 host<->DSP IPC transport.

    The interrupt hookup (CsSstIpcConnectInterrupt, ISR, DPC) is shared by all
    platforms. The message send and FW-ready wait are the ORIGINAL REFERENCE
    IMPLEMENTATION for cAVS 1.5 (Skylake/Kaby Lake/Apollo Lake), SUPERSEDED: no INF
    binds those parts and they are not validated. Comet Lake and Tiger Lake use the
    SOF IPC in sof_ipc.cpp.

    Poll-based for now (no ISR connected yet); an interrupt-driven path is a later
    step. All HIPC registers are on the DSP BAR (see cavs_regs.h).
--*/
#include "sst_ipc.h"
#include "cavs_regs.h"

static VOID IpcDelayMs(ULONG ms)
{
    LARGE_INTEGER d; d.QuadPart = -(LONGLONG)ms * 10000;  // relative, 100ns units
    KeDelayExecutionThread(KernelMode, FALSE, &d);
}

// Read + acknowledge one pending DSP->host message, if any.
BOOLEAN
CsSstIpcPumpPending(_In_ PCSSST_DSP Dsp, _Out_opt_ PCSSST_IPC_MSG OutMsg)
{
    BOOLEAN handled = FALSE;

    // Completion of a prior host->DSP message: DSP raised HIPCIE DONE -> ack (W1C).
    if (CsSstDspRead32(Dsp, CAVS_REG_HIPCIE) & CAVS_HIPCIE_DONE) {
        CsSstDspUpdateBits(Dsp, CAVS_REG_HIPCIE, CAVS_HIPCIE_DONE, CAVS_HIPCIE_DONE);
        handled = TRUE;
    }

    // New DSP->host message (reply or notification): read, report, ack (W1C).
    ULONG hipct = CsSstDspRead32(Dsp, CAVS_REG_HIPCT);
    if (hipct & CAVS_HIPCT_BUSY) {
        ULONG ext = CsSstDspRead32(Dsp, CAVS_REG_HIPCTE);
        if (OutMsg) { OutMsg->Primary = hipct; OutMsg->Extension = ext; }
        CsSstDspUpdateBits(Dsp, CAVS_REG_HIPCT, CAVS_HIPCT_BUSY, CAVS_HIPCT_BUSY);
        handled = TRUE;
    }
    return handled;
}

NTSTATUS
CsSstIpcWaitFwReady(_In_ PCSSST_DSP Dsp, _In_ ULONG TimeoutMs)
{
    PAGED_CODE();
    for (ULONG ms = 0; ; ms++) {
        ULONG hipct = CsSstDspRead32(Dsp, CAVS_REG_HIPCT);
        if (hipct & CAVS_HIPCT_BUSY) {
            // Decode before acking.
            BOOLEAN isNotification = ((hipct >> CAVS_IPC_NOTIFY_RSP_SHIFT) & 1u) == 0;
            ULONG   notifyType     = (hipct >> CAVS_IPC_NOTIFY_TYPE_SHIFT) & CAVS_IPC_NOTIFY_TYPE_MASK;
            // Ack (W1C) so the DSP can continue.
            CsSstDspUpdateBits(Dsp, CAVS_REG_HIPCT, CAVS_HIPCT_BUSY, CAVS_HIPCT_BUSY);

            if (isNotification && notifyType == CAVS_IPC_NOTIFY_FW_READY) {
                DBGPRINT("IPC: FW_READY received (primary=0x%08x)", hipct);
                return STATUS_SUCCESS;
            }
            DBGPRINT("IPC: msg while waiting FW_READY (primary=0x%08x, notify=%u)", hipct, notifyType);
        }
        if (ms >= TimeoutMs) {
            return STATUS_IO_TIMEOUT;
        }
        IpcDelayMs(1);
    }
}

//============================================================================
// Interrupt-driven IPC
//============================================================================

// DPC (DISPATCH_LEVEL): signal waiters now that the ISR saw FW_READY.
static VOID
CsSstIpcDpcRoutine(_In_ PKDPC, _In_opt_ PVOID Context, _In_opt_ PVOID, _In_opt_ PVOID)
{
    PCSSST_DSP dsp = (PCSSST_DSP)Context;
    if (dsp && InterlockedExchange(&dsp->FwReadyFlag, 0) != 0) {
        KeSetEvent(&dsp->BootEvent, IO_NO_INCREMENT, FALSE);
    }
}

// ISR (DIRQL), synchronized by IInterruptSync. Services the DSP IPC/CL-DMA
// interrupt: ack the HIPC handshake, flag FW_READY, and defer the rest to a DPC.
static NTSTATUS
CsSstIpcServiceRoutine(_In_ PINTERRUPTSYNC, _In_opt_ PVOID Context)
{
    PCSSST_DSP dsp = (PCSSST_DSP)Context;
    if (!dsp) {
        return STATUS_UNSUCCESSFUL;
    }

    ULONG adspis = CsSstDspRead32(dsp, CAVS_REG_ADSPIS);
    if ((adspis & (CAVS_ADSPIS_IPC | CAVS_ADSPIS_CLDMA)) == 0) {
        return STATUS_UNSUCCESSFUL;   // not our interrupt
    }

    BOOLEAN queueDpc = FALSE;

    if (adspis & CAVS_ADSPIS_IPC) {
        // Completion of a host->DSP message.
        if (CsSstDspRead32(dsp, CAVS_REG_HIPCIE) & CAVS_HIPCIE_DONE) {
            CsSstDspUpdateBits(dsp, CAVS_REG_HIPCIE, CAVS_HIPCIE_DONE, CAVS_HIPCIE_DONE);
        }
        // New DSP->host message (reply or notification).
        ULONG hipct = CsSstDspRead32(dsp, CAVS_REG_HIPCT);
        if (hipct & CAVS_HIPCT_BUSY) {
            BOOLEAN isNotify = ((hipct >> CAVS_IPC_NOTIFY_RSP_SHIFT) & 1u) == 0;
            ULONG   nt       = (hipct >> CAVS_IPC_NOTIFY_TYPE_SHIFT) & CAVS_IPC_NOTIFY_TYPE_MASK;
            if (isNotify && nt == CAVS_IPC_NOTIFY_FW_READY) {
                InterlockedExchange(&dsp->FwReadyFlag, 1);
                queueDpc = TRUE;
            }
            CsSstDspUpdateBits(dsp, CAVS_REG_HIPCT, CAVS_HIPCT_BUSY, CAVS_HIPCT_BUSY);
        }
    }
    // CL-DMA interrupts are left disabled (poll-based transfer); just ack if seen.

    if (queueDpc) {
        KeInsertQueueDpc(&dsp->IpcDpc, NULL, NULL);
    }
    return STATUS_SUCCESS;
}

NTSTATUS
CsSstIpcConnectInterrupt(_In_ PCSSST_DSP Dsp, _In_ PRESOURCELIST ResourceList)
{
    PAGED_CODE();
    if (!ResourceList->FindTranslatedEntry(CmResourceTypeInterrupt, 0)) {
        return STATUS_NOT_FOUND;   // no interrupt resource -> caller stays poll-based
    }

    KeInitializeEvent(&Dsp->BootEvent, NotificationEvent, FALSE);
    KeInitializeDpc(&Dsp->IpcDpc, CsSstIpcDpcRoutine, Dsp);
    Dsp->FwReadyFlag = 0;

    PINTERRUPTSYNC sync = NULL;
    NTSTATUS status = PcNewInterruptSync(&sync, NULL, ResourceList, 0, InterruptSyncModeNormal);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = sync->RegisterServiceRoutine((PINTERRUPTSYNCROUTINE)CsSstIpcServiceRoutine, Dsp, TRUE);
    if (NT_SUCCESS(status)) {
        status = sync->Connect();
    }
    if (!NT_SUCCESS(status)) {
        sync->Release();
        return status;
    }

    Dsp->InterruptSync   = sync;
    Dsp->InterruptActive = TRUE;
    return STATUS_SUCCESS;
}

VOID
CsSstIpcDisconnectInterrupt(_In_ PCSSST_DSP Dsp)
{
    if (Dsp->InterruptSync) {
        Dsp->InterruptSync->Disconnect();
        Dsp->InterruptSync->Release();
        Dsp->InterruptSync = NULL;
    }
    Dsp->InterruptActive = FALSE;
}

NTSTATUS
CsSstIpcWaitFwReadyEvent(_In_ PCSSST_DSP Dsp, _In_ ULONG TimeoutMs)
{
    PAGED_CODE();
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)TimeoutMs * 10000;   // relative, 100ns units
    NTSTATUS st = KeWaitForSingleObject(&Dsp->BootEvent, Executive, KernelMode, FALSE, &t);
    return (st == STATUS_SUCCESS) ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

// Copy a payload into the DSP downlink mailbox (SRAM window 1), dword by dword.
static VOID
IpcWriteMailbox(_In_ PCSSST_DSP Dsp, _In_reads_bytes_(Size) const VOID* Data, _In_ ULONG Size)
{
    ULONG off = Dsp->Platform->SramBase + Dsp->Platform->SramWindowSize;  // downlink window
    const UCHAR* src = (const UCHAR*)Data;
    ULONG full = Size & ~3u;
    for (ULONG i = 0; i < full; i += 4) {
        ULONG v;
        RtlCopyMemory(&v, src + i, 4);
        CsSstDspWrite32(Dsp, off + i, v);
    }
    if (Size & 3u) {                              // tail bytes -> zero-padded dword
        ULONG v = 0;
        RtlCopyMemory(&v, src + full, Size - full);
        CsSstDspWrite32(Dsp, off + full, v);
    }
}

// NB: when InterruptActive, the ISR acks HIPCIE DONE, so the DONE-poll below can
// race the ISR. Pipeline/module verbs are a not-yet-wired library; when they are
// driven on real hardware we'll switch send-completion to an ISR-signaled event.
NTSTATUS
CsSstIpcSendData(_In_ PCSSST_DSP Dsp, _In_ ULONG Primary, _In_ ULONG Extension,
                 _In_reads_bytes_opt_(Size) const VOID* Data, _In_ ULONG Size, _In_ ULONG TimeoutMs)
{
    PAGED_CODE();
    if (Size > CAVS_MAILBOX_MAX_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    // 1) wait for the initiator channel to be free.
    ULONG ms = 0;
    while (CsSstDspRead32(Dsp, CAVS_REG_HIPCI) & CAVS_HIPCI_BUSY) {
        if (ms++ >= TimeoutMs) { return STATUS_IO_TIMEOUT; }
        IpcDelayMs(1);
    }

    // 2) stage payload (if any) in the downlink mailbox, then post the message.
    if (Data && Size) {
        IpcWriteMailbox(Dsp, Data, Size);
    }
    CsSstDspWrite32(Dsp, CAVS_REG_HIPCIE, Extension);
    CsSstDspWrite32(Dsp, CAVS_REG_HIPCI, Primary | CAVS_HIPCI_BUSY);

    // 3) wait for DONE, then ack (W1C).
    for (ms = 0; ; ms++) {
        if (CsSstDspRead32(Dsp, CAVS_REG_HIPCIE) & CAVS_HIPCIE_DONE) {
            CsSstDspUpdateBits(Dsp, CAVS_REG_HIPCIE, CAVS_HIPCIE_DONE, CAVS_HIPCIE_DONE);
            return STATUS_SUCCESS;
        }
        if (ms >= TimeoutMs) { return STATUS_IO_TIMEOUT; }
        IpcDelayMs(1);
    }
}

NTSTATUS
CsSstIpcSend(_In_ PCSSST_DSP Dsp, _In_ ULONG Primary, _In_ ULONG Extension, _In_ ULONG TimeoutMs)
{
    return CsSstIpcSendData(Dsp, Primary, Extension, NULL, 0, TimeoutMs);
}
