#!/usr/bin/env python3
"""
tplg_parse.py - offline SOF ALSA-topology (.tplg) decoder.

Part of the "offline pre-parse -> replay" topology loader: this host-side tool
fully decodes a board .tplg (magic "CoSA") into widgets (SOF components) with
their vendor tokens, the DAPM graph routes, and PCMs. A later stage turns this
into the exact IPC3 message sequence the kernel driver replays.

Transcribed from the public ALSA topology UAPI (include/uapi/sound/asoc.h) and
the SOF topology tokens (include/uapi/sound/sof/tokens.h) as a specification.

Usage:  python -I tools/tplg_parse.py <file.tplg> [pipeline-substr]
"""
import sys, struct

NAME = 44                      # SNDRV_CTL_ELEM_ID_NAME_MAXLEN
MAGIC = 0x41536F43             # "CoSA"

# block types
T_DAPM_GRAPH, T_DAPM_WIDGET, T_DAI_LINK, T_PCM, T_MANIFEST, T_BACKEND_LINK = 4,5,6,7,8,10

# widget ids
W = {0:'INPUT',1:'OUTPUT',2:'MUX',3:'MIXER',4:'PGA',11:'AIF_IN',12:'AIF_OUT',
     13:'DAI_IN',14:'DAI_OUT',16:'BUFFER',17:'SCHEDULER',18:'EFFECT',20:'SRC'}

# ctl_hdr.type -> fixed control struct size (excludes trailing priv.data)
CTL_FIXED = {1:360, 3:1764, 2:240}   # MIXER, ENUM, BYTES

# a few token names for readability
TOK = {100:'BUF_SIZE',101:'BUF_CAPS',154:'DAI_TYPE',155:'DAI_INDEX',156:'DAI_DIR',
       200:'SCHED_PERIOD',201:'SCHED_PRIORITY',202:'SCHED_MIPS',203:'SCHED_CORE',
       204:'SCHED_FRAMES',205:'SCHED_TIME_DOMAIN',
       400:'COMP_PERIOD_SINK',401:'COMP_PERIOD_SRC',402:'COMP_FORMAT',404:'COMP_CORE',
       406:'COMP_CPC',409:'COMP_IS_PAGES'}

def u32(b,o): return struct.unpack_from('<I', b, o)[0]
def cstr(b,o,n=NAME):
    s = b[o:o+n]; z = s.find(0); return s[:z if z>=0 else n].decode('latin1')

def parse_priv_tokens(b, off, size):
    """Decode snd_soc_tplg_private vendor-array tuples into {token: value}."""
    toks = {}
    end = off + size; p = off
    while p + 12 <= end:
        asize = u32(b,p); atype = u32(b,p+4); nelem = u32(b,p+8)
        if asize < 12 or p + asize > end: break
        e = p + 12
        if atype in (2,3,4,5):          # BOOL/BYTE/WORD/SHORT: {token,value}
            for _ in range(nelem):
                if e+8 > p+asize: break
                toks[u32(b,e)] = u32(b,e+4); e += 8
        elif atype == 1:                # STRING: {token, char[44]}
            for _ in range(nelem):
                if e+4+NAME > p+asize: break
                toks[u32(b,e)] = cstr(b,e+4); e += 4+NAME
        elif atype == 0:                # UUID: {token, char[16]}
            for _ in range(nelem):
                if e+4+16 > p+asize: break
                toks[u32(b,e)] = b[e+4:e+20].hex(); e += 20
        p += asize
    return toks

def parse_widgets(b, off, count):
    widgets = []
    w = off
    for _ in range(count):
        wsize = u32(b,w); wid = u32(b,w+4); name = cstr(b,w+8)
        num_kc = u32(b, w+124)
        priv_size = u32(b, w+128)
        toks = parse_priv_tokens(b, w+132, priv_size) if priv_size else {}
        widgets.append((W.get(wid, 'W%d'%wid), name, toks))
        p = w + wsize + priv_size
        # skip kcontrols
        for _ in range(num_kc):
            ctype = u32(b, p+4)                 # ctl_hdr.type
            fixed = CTL_FIXED.get(ctype, 0)
            if fixed == 0:                       # unknown control: bail on this widget
                p = None; break
            kpriv = u32(b, p + fixed - 4)
            p += fixed + kpriv
        if p is None: break
        w = p
    return widgets

def parse_backend_links(b, off, count):
    """Decode BACKEND_LINK blocks: name + default hw_config + SSP tokens."""
    links = []
    p = off
    for _ in range(count):
        lsize = u32(b, p)
        name = cstr(b, p+8)
        num_hw = u32(b, p+1636)
        default_id = u32(b, p+1640)
        priv_size = u32(b, p+1652)
        # pick the default hw_config (match by id, else first)
        hw = None
        for i in range(min(num_hw, 8)):
            h = p + 676 + i*120
            if u32(b, h+4) == default_id or hw is None:
                hw = {'fmt':u32(b,h+8), 'gated':b[h+12], 'inv_b':b[h+13],
                      'inv_f':b[h+14], 'bclk_prov':b[h+15], 'fsync_prov':b[h+16],
                      'mclk_dir':b[h+17], 'mclk':u32(b,h+20), 'bclk':u32(b,h+24),
                      'fsync':u32(b,h+28), 'tdm_slots':u32(b,h+32),
                      'slot_width':u32(b,h+36), 'tx_slots':u32(b,h+40)}
                if u32(b, h+4) == default_id:
                    break
        toks = parse_priv_tokens(b, p+1656, priv_size) if priv_size else {}
        links.append((name, num_hw, default_id, hw, toks))
        p += lsize + priv_size
    return links

def parse_graph(b, off, count):
    routes = []
    e = off
    for _ in range(count):
        sink = cstr(b,e); ctrl = cstr(b,e+NAME); src = cstr(b,e+2*NAME)
        routes.append((src, sink, ctrl))
        e += 3*NAME
    return routes

def main():
    path = sys.argv[1]
    filt = sys.argv[2] if len(sys.argv) > 2 else None
    b = open(path,'rb').read()
    off = 0; widgets=[]; routes=[]; links=[]
    while off + 36 <= len(b):
        if u32(b,off) != MAGIC: break
        typ=u32(b,off+12); hsz=u32(b,off+16); pay=u32(b,off+24); cnt=u32(b,off+32)
        ps = off + hsz
        if typ == T_DAPM_WIDGET: widgets += parse_widgets(b, ps, cnt)
        elif typ == T_DAPM_GRAPH: routes += parse_graph(b, ps, cnt)
        elif typ == T_BACKEND_LINK: links += parse_backend_links(b, ps, cnt)
        off += hsz + pay

    print(f"== {len(links)} backend DAI links ==")
    for nm,nhw,did,hw,tk in links:
        if filt and filt not in nm: continue
        ts = ' '.join(f"{TOK.get(k,k)}={v}" for k,v in sorted(tk.items(), key=lambda x:str(x[0])))
        print(f"  [{nm:14}] nhw={nhw} def={did} hw={hw}")
        if ts: print(f"       tokens: {ts}")

    print(f"== {len(widgets)} widgets ==")
    for wt,nm,tk in widgets:
        if filt and filt not in nm: continue
        ts = ' '.join(f"{TOK.get(k,k)}={v}" for k,v in sorted(tk.items(), key=lambda x:str(x[0])))
        print(f"  [{wt:9}] {nm:28} {ts}")
    print(f"== {len(routes)} routes ==")
    for src,sink,ctrl in routes:
        if filt and filt not in src and filt not in sink: continue
        print(f"  {src:28} -> {sink:28}" + (f"  [{ctrl}]" if ctrl else ""))

if __name__ == '__main__':
    main()
