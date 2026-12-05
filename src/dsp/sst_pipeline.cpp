/*++
    dsp/sst_pipeline.cpp - cAVS 1.5 pipeline/module IPC verbs.

    ORIGINAL REFERENCE IMPLEMENTATION, SUPERSEDED (cAVS 1.5 only, not bound or
    validated). Comet Lake and Tiger Lake build pipelines from the SOF topology.

    Message encodings from the public Linux skl-sst-ipc as a specification. Note
    the GLB/MOD "type" is shifted into bits 24..28 with no masking (per the kernel
    IPC_GLB_TYPE(x) == (x) << 24); the other fields occupy bits 0..23 / the
    extension word, so there is no overlap.
--*/
#include "sst_pipeline.h"
#include "sst_ipc.h"

// message target (bit 30) / direction (bit 29) / type (bits 24+)
#define MSG_TARGET_FWGEN   0u
#define MSG_TARGET_MOD     1u
#define MSG_DIR_REQUEST    0u

// global firmware message types
#define GLB_CREATE_PPL     17u
#define GLB_DELETE_PPL     18u
#define GLB_SET_PPL_STATE  19u
// module message types
#define MOD_INIT_INSTANCE  0u
#define MOD_LARGE_CFG_SET  4u
#define MOD_BIND           5u
#define MOD_UNBIND         6u

static __forceinline ULONG MsgPrimary(ULONG target, ULONG type)
{
    return (target << CAVS_IPC_MSG_TARGET_SHIFT) |
           (MSG_DIR_REQUEST << CAVS_IPC_MSG_DIR_SHIFT) |
           (type << CAVS_IPC_GLB_TYPE_SHIFT);   // no mask: type spans bits 24..28
}

//============================================================================
// Pipeline lifecycle
//============================================================================
NTSTATUS
CsSstPplCreate(_In_ PCSSST_DSP Dsp, _In_ USHORT MemSizePages, _In_ UCHAR PplType,
               _In_ UCHAR InstanceId, _In_ UCHAR LpMode)
{
    ULONG primary = MsgPrimary(MSG_TARGET_FWGEN, GLB_CREATE_PPL)
                  | ((ULONG)(InstanceId  & 0xFF)  << 16)   // IPC_INSTANCE_ID
                  | ((ULONG)(PplType     & 0x1F)  << 11)   // IPC_PPL_TYPE
                  | ((ULONG)(MemSizePages & 0x7FF) << 0);  // IPC_PPL_MEM_SIZE
    ULONG ext = (ULONG)(LpMode & 0x1) << 0;                // IPC_PPL_LP_MODE
    return CsSstIpcSend(Dsp, primary, ext, CAVS_IPC_MSG_TIMEOUT_MS);
}

NTSTATUS
CsSstPplDelete(_In_ PCSSST_DSP Dsp, _In_ UCHAR InstanceId)
{
    ULONG primary = MsgPrimary(MSG_TARGET_FWGEN, GLB_DELETE_PPL)
                  | ((ULONG)(InstanceId & 0xFF) << 16);
    return CsSstIpcSend(Dsp, primary, 0, CAVS_IPC_MSG_TIMEOUT_MS);
}

NTSTATUS
CsSstPplSetState(_In_ PCSSST_DSP Dsp, _In_ UCHAR InstanceId, _In_ CSSST_PPL_STATE State)
{
    ULONG primary = MsgPrimary(MSG_TARGET_FWGEN, GLB_SET_PPL_STATE)
                  | ((ULONG)(InstanceId & 0xFF) << 16)
                  | ((ULONG)((ULONG)State & 0x1F) << 0);    // IPC_PPL_STATE
    return CsSstIpcSend(Dsp, primary, 0, CAVS_IPC_MSG_TIMEOUT_MS);
}

//============================================================================
// Module lifecycle
//============================================================================
NTSTATUS
CsSstModInitInstance(_In_ PCSSST_DSP Dsp, _In_ USHORT ModuleId, _In_ UCHAR InstanceId,
                     _In_ UCHAR PplInstanceId, _In_ UCHAR CoreId, _In_ UCHAR Domain,
                     _In_reads_bytes_opt_(ParamSize) const VOID* Param, _In_ ULONG ParamSize)
{
    ULONG blockSizeDwords = ParamSize / sizeof(ULONG);   // param_block_size is in dwords
    ULONG primary = MsgPrimary(MSG_TARGET_MOD, MOD_INIT_INSTANCE)
                  | ((ULONG)(InstanceId & 0xFF)  << 16)   // IPC_MOD_INSTANCE_ID
                  | ((ULONG)(ModuleId   & 0xFFFF) << 0);  // IPC_MOD_ID
    ULONG ext = ((ULONG)(CoreId        & 0x1F)   << 24)   // IPC_CORE_ID
              | ((ULONG)(PplInstanceId & 0xFF)   << 16)   // IPC_PPL_INSTANCE_ID
              | ((ULONG)(blockSizeDwords & 0xFFFF) << 0)  // IPC_PARAM_BLOCK_SIZE
              | ((ULONG)(Domain        & 0x1)    << 28);  // IPC_DOMAIN
    return CsSstIpcSendData(Dsp, primary, ext, Param, ParamSize, CAVS_IPC_MSG_TIMEOUT_MS);
}

NTSTATUS
CsSstModBind(_In_ PCSSST_DSP Dsp, _In_ USHORT SrcModuleId, _In_ UCHAR SrcInstanceId,
             _In_ UCHAR SrcQueue, _In_ USHORT DstModuleId, _In_ UCHAR DstInstanceId,
             _In_ UCHAR DstQueue, _In_ BOOLEAN Bind)
{
    ULONG primary = MsgPrimary(MSG_TARGET_MOD, Bind ? MOD_BIND : MOD_UNBIND)
                  | ((ULONG)(SrcInstanceId & 0xFF)  << 16)
                  | ((ULONG)(SrcModuleId   & 0xFFFF) << 0);
    ULONG ext = ((ULONG)(DstModuleId   & 0xFFFF) << 0)    // IPC_DST_MOD_ID
              | ((ULONG)(DstInstanceId & 0xFF)   << 16)   // IPC_DST_MOD_INSTANCE_ID
              | ((ULONG)(DstQueue      & 0x7)    << 24)   // IPC_DST_QUEUE
              | ((ULONG)(SrcQueue      & 0x7)    << 27);  // IPC_SRC_QUEUE
    return CsSstIpcSend(Dsp, primary, ext, CAVS_IPC_MSG_TIMEOUT_MS);
}

NTSTATUS
CsSstModSetLargeConfig(_In_ PCSSST_DSP Dsp, _In_ USHORT ModuleId, _In_ UCHAR InstanceId,
                       _In_ UCHAR LargeParamId, _In_reads_bytes_(Size) const VOID* Data, _In_ ULONG Size)
{
    const UCHAR* p = (const UCHAR*)Data;
    ULONG remaining = Size;
    ULONG offset = 0;
    ULONG initial = 1;

    do {
        ULONG tx = (remaining > CAVS_MAILBOX_MAX_SIZE) ? CAVS_MAILBOX_MAX_SIZE : remaining;
        ULONG final = (tx == remaining) ? 1u : 0u;
        // initial block carries the total size; later blocks carry the running offset.
        ULONG offsetOrSize = initial ? Size : offset;

        ULONG primary = MsgPrimary(MSG_TARGET_MOD, MOD_LARGE_CFG_SET)
                      | ((ULONG)(InstanceId & 0xFF)  << 16)
                      | ((ULONG)(ModuleId   & 0xFFFF) << 0);
        ULONG ext = ((offsetOrSize & 0xFFFFF) << 0)           // IPC_DATA_OFFSET_SZ
                  | (((ULONG)LargeParamId & 0xFF) << 20)      // IPC_LARGE_PARAM_ID
                  | (final   << 28)                           // IPC_FINAL_BLOCK
                  | (initial << 29);                          // IPC_INITIAL_BLOCK

        NTSTATUS st = CsSstIpcSendData(Dsp, primary, ext, p + offset, tx, CAVS_IPC_MSG_TIMEOUT_MS);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        remaining -= tx;
        offset = Size - remaining;
        initial = 0;
    } while (remaining != 0);

    return STATUS_SUCCESS;
}
