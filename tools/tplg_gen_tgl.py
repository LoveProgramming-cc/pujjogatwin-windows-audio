#!/usr/bin/env python3
"""
tplg_gen_tgl.py - SOF IPC3 "replay" blob generator for the Tiger Lake board
(sof-tgl-max98373-rt5682.tplg).

Same offline pre-parse -> replay design as tplg_gen.py (the CML generator), but
with the values decoded from the TGL topology by tplg_parse.py. Kept
standalone from the CML generator so the shipped CML blob can't drift and the
TGL deltas stay in one place - the same reasoning as Cavs20_LoadBaseFirmware.

The speaker pipeline is emitted in SIMPLIFIED form that BYPASSES the on-DSP Maxim
SMART_AMP (DSM) effect: host -> PGA(vol) -> SSP1.OUT, using the real TGL SSP1
TDM params (8 slots, 32-bit, bclk 12.288 MHz); the MAX98373 amps are configured
over I2C by tglrt5682ctl. The speaker pipeline is the FIRST 12 messages at
comp_id base 0 to match the driver's CSSST_SPEAKER_REPLAY_MSGS / stream comp_id.

Blob format (little-endian):  'SRPL' | u32 version | u32 count |
  repeated: u32 msg_size, msg_size bytes (a raw IPC3 message)

Usage:  python -I tools/tplg_gen_tgl.py <out.bin>
"""
import sys, struct

# ---- IPC3 command dwords -----------------------------------------------------
GLB_TPLG   = 0x3 << 28
PIPE_NEW   = GLB_TPLG | (0x010 << 16)
PIPE_COMPLETE = GLB_TPLG | (0x013 << 16)
COMP_NEW   = GLB_TPLG | (0x001 << 16)
COMP_CONN  = GLB_TPLG | (0x003 << 16)
BUFFER_NEW = GLB_TPLG | (0x020 << 16)
GLB_DAI    = 0x8 << 28
DAI_CONFIG = GLB_DAI | (0x001 << 16)

# SOF DAI format field (ASoC DAIFMT packing, same bit layout the CML gen uses):
#   fmt[3:0] | clock-continuous(1<<4) | inv(NB_NF=0) | provider(codec-consumer=4<<12)
# From the decode: SSP1 fmt=5 (DSP_B, MAX98373 TDM), SSP0 fmt=1 (I2S, RT5682),
# both NB_NF, not gated, CPU provides bclk+fsync (codec consumer).
DAI_FMT_SSP1 = 5 | (1 << 4) | 0 | (4 << 12)   # 0x4015  DSP_B (speaker TDM)
# SSP0 headset: Linux sends fmt=0x4001 (I2S, NO continuous-clock bit, codec-consumer).
# The CONT bit (0x10) that works for the SSP1 TDM speaker BREAKS the SSP0 I2S headset
# (silent/garbled) - verified by a bpftrace kprobe on the Linux kernel's DAI_CONFIG.
DAI_FMT_SSP0 = 1 | 0 | 0 | (4 << 12)          # 0x4001  I2S   (headset)

FMT_S16, FMT_S24, FMT_S32 = 0, 1, 2
SOF_DAI_INTEL_SSP, SOF_DAI_INTEL_DMIC, SOF_DAI_INTEL_HDA = 1, 2, 3
SOF_COMP_HOST, SOF_COMP_DAI, SOF_COMP_VOLUME, SOF_COMP_BUFFER = 1, 2, 5, 12

# Component UUIDs (identical to CML - decode confirms the same copier/host/pga).
U_HOST = "0c109d8b786d8f4190a3e0e805d0852b"
U_VOL  = "7e677eb7f45f8841af14fba8bdbf8682"
U_DAI  = "270db0c2bcff5041a51a245c79c5e54b"
U_DMIC = U_DAI

# ---- message primitives (byte-identical to tplg_gen.py) ----------------------
def pipe_new_id(comp_id, pipe_id, sched_id, core, period, priority, mips, frames, time_domain):
    return struct.pack('<12I', 48, PIPE_NEW, comp_id, pipe_id, sched_id, core,
                       period, priority, mips, frames, 0, time_domain)

def comp_base(total, cmd, cid, ctype, pipe_id, ext_len):
    return struct.pack('<7I', total, cmd, cid, ctype, pipe_id, 0, ext_len)

def comp_config(periods_sink, periods_source, frame_fmt):
    return struct.pack('<9I', 36, 0, periods_sink, periods_source, 0, frame_fmt, 0, 0, 0)

def comp_host_p(cid, pipe_id, uuid_hex, direction, periods_sink, periods_source, frame_fmt):
    uuid = bytes.fromhex(uuid_hex)
    total = 28 + 36 + 12 + 16
    return (comp_base(total, COMP_NEW, cid, SOF_COMP_HOST, pipe_id, 16)
            + comp_config(periods_sink, periods_source, frame_fmt)
            + struct.pack('<3I', direction, 0, 0) + uuid)

def comp_buffer_p(cid, pipe_id, size, caps):
    total = 28 + 16
    return comp_base(total, BUFFER_NEW, cid, SOF_COMP_BUFFER, pipe_id, 0) \
         + struct.pack('<4I', size, caps, 0, 0)

def comp_volume_p(cid, pipe_id, uuid_hex, channels, min_value, max_value, ramp, initial_ramp,
                  periods_sink, periods_source, frame_fmt):
    uuid = bytes.fromhex(uuid_hex)
    total = 28 + 36 + 20 + 16
    return (comp_base(total, COMP_NEW, cid, SOF_COMP_VOLUME, pipe_id, 16)
            + comp_config(periods_sink, periods_source, frame_fmt)
            + struct.pack('<5I', channels, min_value, max_value, ramp, initial_ramp) + uuid)

def comp_dai_p(cid, pipe_id, uuid_hex, direction, dai_index, dai_type,
               periods_sink, periods_source, frame_fmt):
    uuid = bytes.fromhex(uuid_hex)
    total = 28 + 36 + 16 + 16
    return (comp_base(total, COMP_NEW, cid, SOF_COMP_DAI, pipe_id, 16)
            + comp_config(periods_sink, periods_source, frame_fmt)
            + struct.pack('<4I', direction, dai_index, dai_type, 0) + uuid)

def comp_connect(source_id, sink_id):
    return struct.pack('<4I', 16, COMP_CONN, source_id, sink_id)

def pipe_complete(comp_id):
    return struct.pack('<3I', 12, PIPE_COMPLETE, comp_id)

def dai_config_ssp(dai_index, fmt, mclk_id, mclk, fsync, bclk, tdm_slots,
                   tx_slots, rx_slots, sample_bits, slot_width, mclk_dir, flags=0,
                   clks_control=0):
    ssp  = struct.pack('<I', 60)
    ssp += struct.pack('<HH', 0, mclk_id)
    ssp += struct.pack('<3I', mclk, fsync, bclk)
    ssp += struct.pack('<3I', tdm_slots, rx_slots, tx_slots)
    ssp += struct.pack('<I', sample_bits)
    ssp += struct.pack('<HH', slot_width, 0)
    ssp += struct.pack('<I', mclk_dir)
    ssp += struct.pack('<HH', 0, 0)                 # frame_pulse_width, tdm_padding
    ssp += struct.pack('<3I', clks_control, 0, 0)   # clks_control, quirks, bclk_delay
    cfg  = struct.pack('<2I', 112, DAI_CONFIG)
    cfg += struct.pack('<2I', SOF_DAI_INTEL_SSP, dai_index)
    cfg += struct.pack('<HBB', fmt, 0, flags)
    cfg += b'\x00' * 32
    cfg += ssp
    return cfg

def dai_config_dmic(dai_index, num_pdm_active, pdmclk_min, pdmclk_max,
                    duty_min, duty_max, fifo_fs, fifo_bits, unmute_ms,
                    driver_ver, pdm_list, flags=0):
    dmic  = struct.pack('<I', 0)
    dmic += struct.pack('<I', driver_ver)
    dmic += struct.pack('<2I', pdmclk_min, pdmclk_max)
    dmic += struct.pack('<I', fifo_fs)
    dmic += struct.pack('<I', 0)
    dmic += struct.pack('<HH', fifo_bits, 0)
    dmic += struct.pack('<HH', duty_min, duty_max)
    dmic += struct.pack('<I', num_pdm_active)
    dmic += struct.pack('<2I', 0, 0)
    dmic += struct.pack('<I', unmute_ms)
    dmic += struct.pack('<5I', 0, 0, 0, 0, 0)
    for i in range(4):
        c = pdm_list[i] if i < len(pdm_list) else (0, 0, 0, 0, 0, 0, 0)
        dmic += struct.pack('<I', 0)
        dmic += struct.pack('<7H', *c)
        dmic += struct.pack('<3H', 0, 0, 0)
    assert len(dmic) == 164, len(dmic)
    cfg  = struct.pack('<2I', 52 + len(dmic), DAI_CONFIG)
    cfg += struct.pack('<2I', SOF_DAI_INTEL_DMIC, dai_index)
    cfg += struct.pack('<HBB', 0, 0, flags)
    cfg += b'\x00' * 32
    cfg += dmic
    assert len(cfg) == 216, len(cfg)
    return cfg

def dai_config_hda(dai_index, rate, channels, flags):
    # sof_ipc_dai_config (52-byte base) + sof_ipc_dai_hda_params {hdr.size, link_dma_ch, rate,
    # channels}, padded to the 216-byte union size the kernel sends. link_dma_ch is
    # DMA_CHAN_INVALID at topology load; the driver re-sends this with HW_PARAMS and the real
    # link DMA channel (stream tag - 1) at stream start. Same as tplg_gen.py.
    cfg  = struct.pack('<2I', 216, DAI_CONFIG)
    cfg += struct.pack('<2I', SOF_DAI_INTEL_HDA, dai_index)
    cfg += struct.pack('<HBB', 0, 0, flags)                 # format, group_id, flags
    cfg += b'\x00' * 32                                     # reserved[8]
    cfg += struct.pack('<4I', 0, 0xFFFFFFFF, rate, channels)
    cfg += b'\x00' * (216 - len(cfg))
    return cfg

# ---- pipelines ---------------------------------------------------------------
def emit_speaker_ssp1(base, pipe_id):
    """TGL speaker, SMART_AMP bypassed: host -> vol -> BUF -> BUF -> SSP1.OUT.
    MUST be exactly 12 messages (CSSST_SPEAKER_REPLAY_MSGS) with host at comp_id
    `base` (=0). SSP1: DSP_B, 8 TDM slots x 32-bit, bclk 12.288 MHz."""
    h, v, b0, b1, d, sc = base, base+1, base+2, base+3, base+4, base+5
    return [
        pipe_new_id(comp_id=sc, pipe_id=pipe_id, sched_id=d, core=0, period=1000,
                    priority=0, mips=5000, frames=0, time_domain=1),
        comp_host_p(h, pipe_id, U_HOST, 0, 2, 0, FMT_S16),   # host buffer = 16-bit (Windows render)
        comp_volume_p(v, pipe_id, U_VOL, 2, 0, 0x10000, 2, 20, 2, 2, FMT_S32),
        comp_buffer_p(b0, pipe_id, 768, 113),
        comp_buffer_p(b1, pipe_id, 768, 113),
        comp_dai_p(d, pipe_id, U_DAI, 0, 1, SOF_DAI_INTEL_SSP, 0, 2, FMT_S32),
        comp_connect(h, b0), comp_connect(b0, v), comp_connect(v, b1), comp_connect(b1, d),
        pipe_complete(sc),
        dai_config_ssp(dai_index=1, fmt=DAI_FMT_SSP1, mclk_id=0, mclk=24576000,
                       fsync=48000, bclk=12288000, tdm_slots=8, tx_slots=3, rx_slots=0,
                       sample_bits=32, slot_width=32, mclk_dir=1),
    ]

def emit_headset_ssp0(base, pipe_id):
    """TGL headset playback: host -> vol -> BUF -> BUF -> SSP0.OUT (RT5682).
    host at comp_id `base` (=6, CSSST_HEADSET_HOST_COMPID). SSP0: I2S, 2 slots x
    32-bit, bclk 3.072 MHz, mclk 24.576 MHz (SSP provides mclk/bclk/fsync). Having
    this pipeline instantiates the SSP0 DAI so its MCLK can be turned on to wake the
    clock-starved RT5682 register core."""
    h, v, b0, b1, d, sc = base, base+1, base+2, base+3, base+4, base+5
    return [
        pipe_new_id(comp_id=sc, pipe_id=pipe_id, sched_id=d, core=0, period=1000,
                    priority=0, mips=5000, frames=0, time_domain=1),
        comp_host_p(h, pipe_id, U_HOST, 0, 2, 0, FMT_S16),
        comp_volume_p(v, pipe_id, U_VOL, 2, 0, 0x10000, 2, 20, 2, 2, FMT_S32),
        comp_buffer_p(b0, pipe_id, 768, 113),
        comp_buffer_p(b1, pipe_id, 768, 113),
        # NOTE (headset WIP): DAI comp S32 + SSP sample_valid_bits=24 is the ONLY combo
        # that produces SSP0 output (16/32 valid_bits -> silent; S24 comp -> silent); it
        # buzzes (garbled). The fw trace shows the SSP0 setup is CLEAN (sscr0=0xc1d00037,
        # bclk 3.072M, ssp_start ok) - the corruption is at the serializer/data level.
        # Resolving it needs Linux's exact fw SSP config (sof-logger) to match.
        comp_dai_p(d, pipe_id, U_DAI, 0, 0, SOF_DAI_INTEL_SSP, 0, 2, FMT_S32),
        comp_connect(h, b0), comp_connect(b0, v), comp_connect(v, b1), comp_connect(b1, d),
        pipe_complete(sc),
        dai_config_ssp(dai_index=0, fmt=DAI_FMT_SSP0, mclk_id=0, mclk=24576000,
                       fsync=48000, bclk=3072000, tdm_slots=2, tx_slots=3, rx_slots=3,
                       sample_bits=32, slot_width=32, mclk_dir=1, clks_control=0),
                       # EXACT Linux SSP0 config (bpftrace sof_ipc3_tx_msg): fmt=0x4001 valid=32
                       # slot=32 bclk=3.072M. rx_slots=3 makes SSP0 FULL-DUPLEX (playback TX +
                       # headset-mic capture RX, Linux-confirmed rx=3 tx=3) - see emit_headset_mic_ssp0.
    ]

def emit_headset_mic_ssp0(base, pipe_id):
    """TGL headset mic capture: SSP0.IN (RT5682 ADC) -> BUF -> host. Full-duplex with
    the SSP0 headset playback DAI (same fmt/clocks, rx_slots=3). host at comp_id `base`
    (= CSSST_HEADSET_MIC_COMPID)."""
    h, b0, d, sc = base, base+1, base+2, base+3
    return [
        pipe_new_id(comp_id=sc, pipe_id=pipe_id, sched_id=d, core=0, period=1000,
                    priority=0, mips=5000, frames=0, time_domain=1),
        comp_host_p(h, pipe_id, U_HOST, 1, 0, 2, FMT_S16),              # capture host (dir=1)
        comp_buffer_p(b0, pipe_id, 1536, 113),
        comp_dai_p(d, pipe_id, U_DAI, 1, 0, SOF_DAI_INTEL_SSP, 2, 0, FMT_S32),  # SSP0 RX (dir=1)
        comp_connect(d, b0), comp_connect(b0, h),
        pipe_complete(sc),
        dai_config_ssp(dai_index=0, fmt=DAI_FMT_SSP0, mclk_id=0, mclk=24576000,
                       fsync=48000, bclk=3072000, tdm_slots=2, tx_slots=3, rx_slots=3,
                       sample_bits=32, slot_width=32, mclk_dir=1, clks_control=0),
    ]

def emit_dmic0(base, pipe_id, dai_index, num_pdm_active, pdm_list, fifo_fs=48000):
    """TGL DMIC0 capture: DMIC0.IN -> BUF -> host(PCM99C). Runs on core 0 (the
    board topology schedules it on core 1, which this driver does not power up)."""
    h, b0, d, sc = base, base+1, base+2, base+3
    return [
        pipe_new_id(comp_id=sc, pipe_id=pipe_id, sched_id=d, core=0, period=1000,
                    priority=0, mips=5000, frames=0, time_domain=1),
        comp_host_p(h, pipe_id, U_HOST, 1, 0, 2, 0),
        comp_buffer_p(b0, pipe_id, 1536, 113),
        comp_dai_p(d, pipe_id, U_DMIC, 1, dai_index, SOF_DAI_INTEL_DMIC, 2, 0, FMT_S32),
        comp_connect(d, b0), comp_connect(b0, h),
        pipe_complete(sc),
        dai_config_dmic(dai_index, num_pdm_active, 2400000, 4800000, 40, 60,
                        fifo_fs, 32, 20, 1, pdm_list),
    ]

def emit_hdmi_hda(base, pipe_id, dai_index):
    """TGL HDMI/DP playback: host -> BUF -> vol -> BUF -> iDisp<dai_index+1> (HDA link DAI).
    host at comp_id `base` (= CSSST_HDMI_HOST_COMPID, vol = base+1 = CSSST_HDMI_VOL_COMPID).
    The board's HDA0.OUT pipeline: volume + DAI s32le, 48 kHz / 2ch (decode: iDisp1 =
    DAI_TYPE HDA, DAI_INDEX 0) - the same shape as the CML HDMI pipeline."""
    h, v, b0, b1, d, sc = base, base+1, base+2, base+3, base+4, base+5
    return [
        pipe_new_id(comp_id=sc, pipe_id=pipe_id, sched_id=d, core=0, period=1000,
                    priority=0, mips=5000, frames=0, time_domain=1),
        comp_host_p(h, pipe_id, U_HOST, 0, 2, 0, FMT_S16),
        comp_volume_p(v, pipe_id, U_VOL, 2, 0, 0x10000, 2, 20, 2, 2, FMT_S32),
        comp_buffer_p(b0, pipe_id, 768, 113),
        comp_buffer_p(b1, pipe_id, 768, 113),
        comp_dai_p(d, pipe_id, U_DAI, 0, dai_index, SOF_DAI_INTEL_HDA, 0, 2, FMT_S32),
        comp_connect(h, b0), comp_connect(b0, v), comp_connect(v, b1), comp_connect(b1, d),
        pipe_complete(sc),
        dai_config_hda(dai_index, 48000, 2, flags=1),
    ]

def main():
    out = sys.argv[1]
    # SPEAKER first (pipe 1, base 0) -> first 12 msgs = CSSST_SPEAKER_REPLAY_MSGS.
    msgs  = emit_speaker_ssp1(base=0, pipe_id=1)
    # HEADSET playback (pipe 2, base 6 = CSSST_HEADSET_HOST_COMPID) on SSP0 (RT5682).
    # Instantiates the SSP0 DAI so its MCLK can be turned on to wake the codec.
    msgs += emit_headset_ssp0(base=6, pipe_id=2)
    # DMIC0 (pipe 4, base 12), 4ch/48k, both PDM controllers (mic A+B) - the
    # proven CML config; the board's internal mics span both controllers.
    msgs += emit_dmic0(base=12, pipe_id=4, dai_index=0, num_pdm_active=2,
                       pdm_list=[(0, 1, 1, 0, 0, 0, 0), (1, 1, 1, 0, 0, 0, 0)])
    # HEADSET MIC capture (pipe 5, base 16 = CSSST_HEADSET_MIC_COMPID) on SSP0 (RT5682
    # ADC), full-duplex with the SSP0 headset playback.
    msgs += emit_headset_mic_ssp0(base=16, pipe_id=5)
    # HDMI/DP playback (pipe 6, base 26 = CSSST_HDMI_HOST_COMPID) on iDisp1 (HDA link DAI 0,
    # the display codec's first converter). Last, so a failure here can't affect the others.
    msgs += emit_hdmi_hda(base=26, pipe_id=6, dai_index=0)
    blob = b'SRPL' + struct.pack('<II', 1, len(msgs))
    for m in msgs:
        blob += struct.pack('<I', len(m)) + m
    open(out, 'wb').write(blob)
    print(f"wrote {out}: {len(msgs)} messages, {len(blob)} bytes "
          f"(speaker=first 12, hdmi=last 12)")
    for i, m in enumerate(msgs):
        print(f"  msg[{i:2}] len={len(m):3} cmd=0x{struct.unpack_from('<I', m, 4)[0]:08x}")

if __name__ == '__main__':
    main()
