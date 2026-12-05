/*++
    dsp/sof_tplg.h - SOF topology (.tplg) parsing for the cAVS 1.8 SOF path.

    The SOF firmware runs an empty DSP until the host builds the audio pipeline
    graph over IPC. That graph is described by a board-specific ALSA topology
    file (.tplg, magic "CoSA"): a sequence of typed blocks (manifest, DAPM
    widgets = SOF components, PCMs, backend DAI links, graph routes) whose vendor
    private data carries the SOF component tokens.

    This is the start of the topology loader. First step: locate + read the board
    .tplg and walk its block structure to inventory the pipelines/PCMs/DAIs, which
    the subsequent steps turn into PIPE_NEW/COMP_NEW/CONNECT IPC messages.

    Format transcribed from the public ALSA topology UAPI (include/uapi/sound/
    asoc.h) and the SOF topology tokens as a specification.
--*/
#ifndef _CSSST_SOF_TPLG_H_
#define _CSSST_SOF_TPLG_H_

#include "sst_dsp.h"

EXTERN_C_START

// ALSA topology block header magic ("CoSA").
#define SND_SOC_TPLG_MAGIC          0x41536F43

// Topology block types (snd_soc_tplg_hdr.type).
#define SND_SOC_TPLG_TYPE_MIXER         1
#define SND_SOC_TPLG_TYPE_BYTES         2
#define SND_SOC_TPLG_TYPE_ENUM          3
#define SND_SOC_TPLG_TYPE_DAPM_GRAPH    4
#define SND_SOC_TPLG_TYPE_DAPM_WIDGET   5
#define SND_SOC_TPLG_TYPE_DAI_LINK      6
#define SND_SOC_TPLG_TYPE_PCM           7
#define SND_SOC_TPLG_TYPE_MANIFEST      8
#define SND_SOC_TPLG_TYPE_CODEC_LINK    9
#define SND_SOC_TPLG_TYPE_BACKEND_LINK  10
#define SND_SOC_TPLG_TYPE_PDATA         11
#define SND_SOC_TPLG_TYPE_DAI           12

// DAPM widget types (snd_soc_tplg_dapm_widget.id) relevant to SOF components.
#define SND_SOC_TPLG_DAPM_PGA           4
#define SND_SOC_TPLG_DAPM_AIF_IN        11   // host DMA in  (playback)
#define SND_SOC_TPLG_DAPM_AIF_OUT       12   // host DMA out (capture)
#define SND_SOC_TPLG_DAPM_DAI_IN        13   // DAI copier in
#define SND_SOC_TPLG_DAPM_DAI_OUT       14   // DAI copier out
#define SND_SOC_TPLG_DAPM_BUFFER        16
#define SND_SOC_TPLG_DAPM_SCHEDULER     17   // pipeline

// Read the board topology file and inventory its blocks (pipelines/PCMs/DAIs)
// into Dsp->Tplg*. PASSIVE_LEVEL. Foundation for the IPC topology loader.
NTSTATUS CsSstSofTplgParse(_In_ PCSSST_DSP Dsp, _In_ PCWSTR FileName);

EXTERN_C_END

#endif // _CSSST_SOF_TPLG_H_
