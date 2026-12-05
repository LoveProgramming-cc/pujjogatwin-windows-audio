/*++
    dsp/sst_pipeline.h - cAVS 1.5 pipeline/module IPC verbs.

    ORIGINAL REFERENCE IMPLEMENTATION, SUPERSEDED (cAVS 1.5 only, not bound or
    validated; see sst_pipeline.cpp).

    The "verbs" for building a DSP processing graph, layered on the IPC transport
    (sst_ipc). Transcribed from the public Linux skl-sst-ipc message formats as a
    specification. These build the messages; the actual module graph + per-module
    configs (topology) are hardware-specific and come later, once we have the NHLT
    / topology data and hardware to validate against.
--*/
#ifndef _CSSST_PIPELINE_H_
#define _CSSST_PIPELINE_H_

#include "sst_dsp.h"

EXTERN_C_START

// Pipeline run states (enum skl_ipc_pipeline_state).
typedef enum _CSSST_PPL_STATE {
    CsSstPplInvalid       = 0,
    CsSstPplUninitialized = 1,
    CsSstPplReset         = 2,
    CsSstPplPaused        = 3,
    CsSstPplRunning       = 4,
    CsSstPplErrorStop     = 5,
    CsSstPplSaved         = 6,
    CsSstPplRestored      = 7,
} CSSST_PPL_STATE;

// Pipeline lifecycle (global firmware messages).
NTSTATUS CsSstPplCreate(_In_ PCSSST_DSP Dsp, _In_ USHORT MemSizePages, _In_ UCHAR PplType,
                        _In_ UCHAR InstanceId, _In_ UCHAR LpMode);
NTSTATUS CsSstPplDelete(_In_ PCSSST_DSP Dsp, _In_ UCHAR InstanceId);
NTSTATUS CsSstPplSetState(_In_ PCSSST_DSP Dsp, _In_ UCHAR InstanceId, _In_ CSSST_PPL_STATE State);

// Module lifecycle (module-target messages).
NTSTATUS CsSstModInitInstance(_In_ PCSSST_DSP Dsp, _In_ USHORT ModuleId, _In_ UCHAR InstanceId,
                              _In_ UCHAR PplInstanceId, _In_ UCHAR CoreId, _In_ UCHAR Domain,
                              _In_reads_bytes_opt_(ParamSize) const VOID* Param, _In_ ULONG ParamSize);
NTSTATUS CsSstModBind(_In_ PCSSST_DSP Dsp, _In_ USHORT SrcModuleId, _In_ UCHAR SrcInstanceId,
                      _In_ UCHAR SrcQueue, _In_ USHORT DstModuleId, _In_ UCHAR DstInstanceId,
                      _In_ UCHAR DstQueue, _In_ BOOLEAN Bind);
NTSTATUS CsSstModSetLargeConfig(_In_ PCSSST_DSP Dsp, _In_ USHORT ModuleId, _In_ UCHAR InstanceId,
                                _In_ UCHAR LargeParamId,
                                _In_reads_bytes_(Size) const VOID* Data, _In_ ULONG Size);

EXTERN_C_END

#endif // _CSSST_PIPELINE_H_
