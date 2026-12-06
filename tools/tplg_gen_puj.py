"""Compile the Pujjogatwin IPC3 headset and microphone paths from the Nissa topology."""
import hashlib
from pathlib import Path
import struct
import tplg_gen_tgl as ipc
import tplg_parse as topo

ROOT = Path(__file__).resolve().parents[1]
FW = ROOT / "firmware" / "adln"
TPLG = FW / "sof-adl-rt1019-rt5682.tplg"
DIGEST = "03428c622921d0b39d48d9d431c11f32e2495b28b67f8a7c00cdd370c0cf7f5c"
FORMATS = {"s16le": 0, "s24le": 1, "s32le": 2}


def decode(data):
    if hashlib.sha256(data).hexdigest() != DIGEST:
        raise ValueError("Unsupported topology revision")
    widgets, edges, links = {}, [], {}
    pos = 0
    while pos < len(data):
        magic, _, _, kind, header, _, length, _, count = struct.unpack_from("<9I", data, pos)
        start = pos + header
        if magic != topo.MAGIC or header < 36 or start + length > len(data):
            raise ValueError("Invalid topology block")
        if kind == topo.T_DAPM_WIDGET:
            for typ, name, tokens in topo.parse_widgets(data, start, count):
                widgets[name] = (typ, tokens)
        if kind == topo.T_DAPM_GRAPH:
            edges.extend((a, b) for a, b, _ in topo.parse_graph(data, start, count))
        if kind == topo.T_BACKEND_LINK:
            offset = start
            for _ in range(count):
                name, _, default, hw, tokens = topo.parse_backend_links(data, offset, 1)[0]
                if name in ("SSP0-Codec", "SSP1-Codec"):
                    hw_offset = offset + 676
                    if topo.u32(data, hw_offset + 4) != default:
                        raise ValueError("Unexpected SSP hardware configuration")
                    hw["rx_slots"] = topo.u32(data, hw_offset + 44)
                links[name] = (hw, tokens)
                offset += topo.u32(data, offset) + topo.u32(data, offset+1652)
        pos = start + length
    return widgets, edges, links


def speaker_coefficients(data):
    """Read the binary controls associated with the three speaker effects."""
    result = {}
    pos = 0
    while pos < len(data):
        _, _, _, kind, hdr, _, length, index, count = struct.unpack_from("<9I", data, pos)
        cursor = pos + hdr
        if kind == topo.T_DAPM_WIDGET and index == 1:
            for _ in range(count):
                name = topo.cstr(data, cursor + 8)
                controls = topo.u32(data, cursor + 124)
                cursor += topo.u32(data, cursor) + topo.u32(data, cursor + 128)
                for _ in range(controls):
                    control_type = topo.u32(data, cursor + 4)
                    fixed = topo.CTL_FIXED[control_type]
                    size = topo.u32(data, cursor + fixed - 4)
                    payload = data[cursor+fixed:cursor+fixed+size]
                    if control_type == 2 and size:
                        if payload[:4] != b"SOF\0" or topo.u32(payload, 8) != size-32:
                            raise ValueError(f"Invalid control on {name}")
                        result[name] = payload
                    cursor += fixed + size
        pos += hdr + length
    return result


def effect_message(cid, pid, name, tokens, periods, coefficients):
    component_type = {"EQIIR":13, "DEMUX":18, "MULTIBAND_DRC":0}[tokens[900]]
    data = coefficients[name][32:]
    if 100 + 16 + len(data) > 384:
        data = b""  # Large controls are transmitted with SET_DATA after construction.
    uid = bytes.fromhex(tokens[405])
    total = 100 + len(data) + len(uid)
    return (ipc.comp_base(total, ipc.COMP_NEW, cid, component_type, pid, len(uid))
            + ipc.comp_config(*periods) + struct.pack("<9I", len(data), *([0]*8))
            + data + uid)


def binary_control(cid, payload):
    """Send IPC3 binary controls using the original topology ABI header on each fragment."""
    abi, data = payload[:32], payload[32:]
    chunk_size = 384 - 92 - len(abi)
    for index, offset in enumerate(range(0, len(data), chunk_size)):
        part = data[offset:offset + chunk_size]
        size = 92 + len(abi) + len(part)
        header = bytearray(92)
        struct.pack_into("<7I", header, 0, size, 0x50030000, 0, cid, 5, 3, 0)
        struct.pack_into("<3I", header, 56, len(part), len(data) - offset - len(part), index)
        yield bytes(header) + abi + part


def enable_drc(cid):
    # IPC3 SOF_CTRL_CMD_SWITCH, one value for the topology's mono switch control.
    message = bytearray(100)
    struct.pack_into("<7I", message, 0, len(message), 0x50010000, 0, cid, 1, 2, 0)
    struct.pack_into("<I", message, 56, 1)
    struct.pack_into("<II", message, 92, 0, 1)
    return bytes(message)


def ssp_config(link):
    hw, t = link
    if (hw["fmt"], hw["bclk_prov"], hw["fsync_prov"], hw["inv_b"], hw["inv_f"]) != (1, 1, 1, 0, 0):
        raise ValueError("Expected normal polarity, DSP-provided I2S")
    return ipc.dai_config_ssp(t[155], 0x4001, t[501], hw["mclk"], hw["fsync"],
                              hw["bclk"], hw["tdm_slots"], hw["tx_slots"], hw["rx_slots"],
                              t[502], hw["slot_width"], hw["mclk_dir"], clks_control=t[500])


def compile_path(widgets, edges, names, pipeline, dai, scheduler, coefficients=None):
    # Exposed WaveRT host IDs stay stable even when a path's internal graph changes.
    comp = dict(names)
    sched_id = max(comp.values()) + 1
    sched = widgets[scheduler][1]
    # This host boots the primary core. Keep each entire path local to that core.
    messages = [ipc.pipe_new_id(sched_id, pipeline, comp[dai], 0, sched[200],
                                sched[201], sched[202], sched[204], sched[205])]
    for name, cid in names:
        typ, t = widgets[name]
        if typ == "BUFFER":
            m = ipc.comp_buffer_p(cid, pipeline, t[100], t[101])
        else:
            fmt = FORMATS[t.get(402, "s16le")]
            periods = (t[400], t[401], fmt)
            if typ.startswith("AIF_"):
                m = ipc.comp_host_p(cid, pipeline, t[405], int(typ == "AIF_OUT"), *periods)
            elif typ == "EFFECT":
                m = effect_message(cid, pipeline, name, t, periods, coefficients)
            elif typ == "PGA":
                m = ipc.comp_volume_p(cid, pipeline, t[405], 2, 0, 1 << 16, t[250], t[251], *periods)
            elif typ.startswith("DAI_"):
                dai_type = {"SSP": ipc.SOF_DAI_INTEL_SSP, "DMIC": ipc.SOF_DAI_INTEL_DMIC}[t[154]]
                m = ipc.comp_dai_p(cid, pipeline, t[405], t[156], t[155], dai_type, *periods)
            else:
                raise ValueError(f"Unexpected widget {typ} in {name}")
        messages.append(m)
    route = [(comp[a], comp[b]) for a,b in edges if a in comp and b in comp]
    if len(route) != len(comp)-1:
        raise ValueError("Incomplete route")
    messages.extend(ipc.comp_connect(a,b) for a,b in route)
    messages.append(ipc.pipe_complete(sched_id))
    return messages


def main():
    widgets, edges, links = decode(TPLG.read_bytes())
    hs = ssp_config(links["SSP0-Codec"])
    spk = ssp_config(links["SSP1-Codec"])
    _, t = links["dmic01"]
    # The generic Nissa link includes two PDM controllers. This SKU wires A/B on PDM0.
    mic = ipc.dai_config_dmic(0, 1, t[601], t[602], t[603], t[604], t[608], t[609],
                              t[610], t[600], [(0, 1, 1, 0, 0, 0, 0)])
    # The raw DMIC path and the protected speaker share the single active DSP core.
    # Give capture a full speaker scheduling interval of headroom on each side.
    raw_sched = widgets["PIPELINE.10.DMIC0.IN"][1]
    speaker_period = widgets["PIPELINE.1.SSP1.OUT"][1][200]
    base_period = raw_sched[200]
    if base_period != 1000 or speaker_period != 10000:
        raise ValueError("Unexpected raw DMIC or speaker scheduling period")
    widgets["BUF10.0"][1][100] *= speaker_period // base_period
    raw_sched[200] = speaker_period
    paths = [
        (10, "DMIC0.IN", [("PCM99C",12),("BUF10.0",13),("DMIC0.IN",14)], mic),
        (2, "SSP0.OUT", [("PCM1P",6),("PGA2.0",7),("BUF2.0",8),("BUF2.1",9),("SSP0.OUT",10)], hs),
        (3, "SSP0.IN", [("PCM1C",16),("PGA3.0",17),("BUF3.0",18),("BUF3.1",19),("SSP0.IN",20)], None),
    ]
    messages = []
    for pid, dai, nodes, config in paths:
        messages.extend(compile_path(widgets, edges, nodes, pid, dai, f"PIPELINE.{pid}.{dai}"))
        if config:
            messages.append(config)
    io_messages = len(messages)
    speaker = [("PCM0P",0), ("PGA1.1",1), ("MULTIBAND_DRC1.0",32), ("EQIIR1.0",33),
               ("MUXDEMUX1.0",34), ("SSP1.OUT",35)]
    speaker.extend((f"BUF1.{i}",36+i) for i in range(5))
    effects = speaker_coefficients(TPLG.read_bytes())
    firmware = (FW/"puj-adln.ri").read_bytes()
    for name in effects:
        if bytes.fromhex(widgets[name][1][405]) not in firmware:
            raise ValueError(f"Missing firmware effect {name}")
    messages += compile_path(widgets, edges, speaker, 1, "SSP1.OUT", "PIPELINE.1.SSP1.OUT", effects)
    messages.append(spk)
    messages.extend(binary_control(32, effects["MULTIBAND_DRC1.0"]))
    messages.append(enable_drc(32))
    replay = bytearray(struct.pack("<4sII", b"SRPL", 1, len(messages)))
    for m in messages:
        if struct.unpack_from("<I", m)[0] != len(m):
            raise ValueError("Malformed IPC message")
        replay.extend(struct.pack("<I", len(m)) + m)
    (FW / "puj-io.bin").write_bytes(replay)
    header = ["// Generated from the checked Nissa 3.11 topology.", "#pragma once",
              f"#define PUJ_IO_MESSAGES {io_messages}", f"#define PUJ_ALL_MESSAGES {len(messages)}"]
    for label, buf in (("PujHeadsetConfig", hs), ("PujSpeakerConfig", spk)):
        header.append(f"static const unsigned char {label}[] = {{")
        for i in range(0, len(buf), 12):
            header.append("    " + ", ".join(f"0x{x:02x}" for x in buf[i:i+12]) + ",")
        header.append("};")
    (ROOT / "src/dsp/puj_dai.h").write_text("\n".join(header)+"\n", encoding="ascii")
    print(f"{len(messages)} verified-size IPC messages, {len(replay)} bytes")


if __name__ == "__main__":
    main()
