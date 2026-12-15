#!/usr/bin/env python3
"""Scan a raw cs16 capture for LoRa packets on one channel and decode them,
printing MeshCore packet summaries (type, route, path, advert names)."""
import sys, argparse, struct, numpy as np
sys.path.insert(0, __import__("os").path.dirname(__file__))
import lora_ref as L

ROUTES = {0: "T-FLOOD", 1: "FLOOD", 2: "DIRECT", 3: "T-DIRECT"}
TYPES = {0: "REQ", 1: "RESPONSE", 2: "TXT_MSG", 3: "ACK", 4: "ADVERT", 5: "GRP_TXT", 6: "GRP_DATA",
         7: "ANON_REQ", 8: "PATH", 9: "TRACE", 10: "MULTIPART", 11: "CONTROL", 15: "RAW_CUSTOM"}
ADV = {0: "none", 1: "chat", 2: "repeater", 3: "room", 4: "sensor"}

def meshcore_summary(p):
    if not p:
        return "empty"
    h = p[0]; route = h & 3; ptype = (h >> 2) & 0xF; ver = h >> 6
    i = 1
    if route in (0, 3):
        i += 4
    if i >= len(p):
        return "truncated"
    pl = p[i]; i += 1
    hs = (pl >> 6) + 1; hc = pl & 63
    path = p[i:i + hs * hc]; i += hs * hc
    body = p[i:]
    s = f"{ROUTES[route]:8s} {TYPES.get(ptype, ptype)!s:9s} v{ver} hops={hc}"
    if hc:
        s += " path=" + ",".join(path[k*hs:(k+1)*hs].hex() for k in range(hc))
    if ptype == 4 and len(body) >= 32 + 4 + 64 + 1:
        pub = body[:32]; ts = struct.unpack("<I", body[32:36])[0]; ad = body[100:]
        fl = ad[0]; j = 1; extra = ""
        if fl & 0x10 and len(ad) >= j + 8:
            lat, lon = struct.unpack("<ii", ad[j:j+8]); j += 8; extra += f" loc={lat/1e6:.4f},{lon/1e6:.4f}"
        if fl & 0x20: j += 2
        if fl & 0x40: j += 2
        name = ad[j:].decode("utf-8", "replace") if fl & 0x80 else ""
        s += f" | {ADV.get(fl & 0xF, fl & 0xF)} '{name}' key={pub[:4].hex()}.. ts={ts}{extra}"
    return s

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--fs", type=float, default=1e6)
    ap.add_argument("--foff", type=float, default=250e3)
    ap.add_argument("--bw", type=float, default=62.5e3)
    ap.add_argument("--sf", type=int, default=7)
    ap.add_argument("--chunk", type=float, default=10.0, help="seconds per processing chunk")
    a = ap.parse_args()
    raw = np.memmap(a.file, dtype=np.int16, mode="r")
    n = len(raw) // 2
    os_ = 4; D = int(a.fs / (a.bw * os_)); fs2 = a.fs / D
    N = 1 << a.sf
    CH = int(a.chunk * a.fs); OV = int(1.5 * a.fs)       # overlap so packets on chunk edges survive
    found = []; last_end = -1
    pos = 0
    while pos < n:
        s = raw[2*pos: 2*min(n, pos + CH + OV)].astype(np.float32)
        z = (s[0::2] + 1j * s[1::2]).astype(np.complex64)
        y = L.lowpass_decimate(z, a.fs, a.foff, a.bw, os_)
        y *= np.exp(-2j*np.pi*a.foff/a.fs*pos)                  # keep mixer phase continuous (cosmetic)
        p = np.abs(y) ** 2
        blk = N * os_
        e = p[: len(p) // blk * blk].reshape(-1, blk).mean(1)
        nf = np.percentile(e, 20)
        hot = np.where(e > 6 * nf)[0]
        if len(hot):
            groups = np.split(hot, np.where(np.diff(hot) > 2)[0] + 1)
            for g in groups:
                if len(g) < 12:            # shorter than preamble -> not a MeshCore packet
                    continue
                a0 = max(0, (g[0] - 2) * blk); a1 = min(len(y), (g[-1] + 3) * blk)
                t_abs = pos / a.fs + a0 / fs2
                if t_abs < last_end - 0.05 or a0 / fs2 >= a.chunk + 0.05:
                    continue               # already handled in previous chunk / belongs to next
                seg = y[a0:a1]
                best = None
                for ph in range(os_):
                    r = L.demod_packet(seg[ph::os_], a.sf)
                    if r is None or not r["syms"]:
                        continue
                    q = np.median([v for _, v in r["syms"][:16]])
                    if best is None or q > best[0]:
                        best = (q, r)
                snr = 10 * np.log10(e[g].mean() / nf)
                if best is None:
                    print(f"{t_abs:8.3f}s  {len(g)*blk/fs2*1e3:5.0f} ms  {snr:4.1f} dB  no LoRa preamble")
                    continue
                r = best[1]
                d = L.decode_symbols([v for v, _ in r["syms"]], a.sf)
                cfo_hz = r["cfo_bins"] * a.bw / N
                tag = f"{t_abs:8.3f}s  {len(g)*blk/fs2*1e3:5.0f} ms  {snr:4.1f} dB  cfo {cfo_hz:+6.0f} Hz  sync {r['sync']}"
                if d is None or not d["hdr_ok"]:
                    print(tag, " header FAIL"); continue
                if "payload" not in d:
                    print(tag, f" len={d['len']} cr={d['cr']}", d.get("err", "")); continue
                ok = d.get("crc_ok")
                print(tag, f" len={d['len']:3d} CR4/{4+d['cr']} CRC {'OK ' if ok else 'BAD'} ",
                      meshcore_summary(d["payload"]) if ok else d["payload"][:8].hex())
                found.append((t_abs, d))
                last_end = t_abs + len(g) * blk / fs2
        pos += CH
    print(f"\n{sum(1 for _, d in found if d.get('crc_ok'))} packets with valid CRC")

if __name__ == "__main__":
    main()
