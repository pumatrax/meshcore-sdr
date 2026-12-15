#!/usr/bin/env python3
"""
Reference LoRa PHY (modulator + demodulator) in numpy, used to validate the
real-time C++ implementation against captured MeshCore traffic.

Conventions (to be confirmed on real captures, see VARIANT flags):
  - chirp symbol value s -> cyclic shift s of the base upchirp
  - TX symbol = gray_to_binary(interleaved_word) + 1   (mod N)
  - reduced-rate (header / LDRO) words carry SF-2 bits in the top bits
  - header: 5 nibbles [len_hi, len_lo, cr<<1|crc, chk4, chk3..0], CR 4/8
  - payload whitened with LFSR x^8+x^6+x^5+x^4+1 seeded 0xFF, CRC-16/CCITT
"""
import numpy as np, sys, argparse

# ---------------------------------------------------------------- primitives
def upchirp(N, os=1):
    n = np.arange(N * os) / os
    return np.exp(1j * np.pi * (n * n / N - n)).astype(np.complex64)

def chirp_sym(s, N, os=1):
    """Upchirp cyclically shifted by s chips (phase-continuous within symbol)."""
    # exact cyclic shift of the base chirp: x[n] = u((n + s) mod N)
    m = np.mod(np.arange(N * os) / os + s, N)
    return np.exp(1j * np.pi * (m * m / N - m)).astype(np.complex64)

def whitening_seq(n):
    s, out = 0xFF, []
    for _ in range(n):
        out.append(s)
        b = ((s >> 7) ^ (s >> 5) ^ (s >> 4) ^ (s >> 3)) & 1
        s = ((s << 1) | b) & 0xFF
    return out

def crc16(data):
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc

def lora_payload_crc(p):
    if len(p) < 2:
        return 0  # undefined for tiny payloads; not used by MeshCore
    c = crc16(p[:-2])
    return c ^ p[-1] ^ (p[-2] << 8)

def header_checksum(n0, n1, n2):
    b = lambda x, i: (x >> i) & 1
    c4 = b(n0,3) ^ b(n0,2) ^ b(n0,1) ^ b(n0,0)
    c3 = b(n0,3) ^ b(n1,3) ^ b(n1,2) ^ b(n1,1) ^ b(n2,0)
    c2 = b(n0,2) ^ b(n1,3) ^ b(n1,0) ^ b(n2,3) ^ b(n2,1)
    c1 = b(n0,1) ^ b(n1,2) ^ b(n1,0) ^ b(n2,2) ^ b(n2,1) ^ b(n2,0)
    c0 = b(n0,0) ^ b(n1,1) ^ b(n2,3) ^ b(n2,2) ^ b(n2,1) ^ b(n2,0)
    return (c4 << 4) | (c3 << 3) | (c2 << 2) | (c1 << 1) | c0

def hamming_enc(nib, cr):
    d = [(nib >> i) & 1 for i in range(4)]               # d[0]=LSB
    p0 = d[0] ^ d[1] ^ d[2]
    p1 = d[1] ^ d[2] ^ d[3]
    p2 = d[0] ^ d[1] ^ d[3]
    p3 = d[0] ^ d[2] ^ d[3]
    p4 = d[0] ^ d[1] ^ d[2] ^ d[3]
    if cr == 1:
        bits = d + [p4]
    else:
        bits = (d + [p0, p1, p2, p3])[:4 + cr]
    return bits                                           # MSB-first list

def hamming_dec(bits, cr):
    """bits: MSB-first codeword. Returns (nibble, ok). Corrects 1 bit for CR4/7,4/8."""
    bits = list(bits)
    if cr >= 3:
        best = None
        for flip in [None] + list(range(len(bits))):
            b = bits[:]
            if flip is not None:
                b[flip] ^= 1
            nib = sum(b[i] << i for i in range(4))
            if hamming_enc(nib, cr) == b:
                return nib, flip is None
        return sum(bits[i] << i for i in range(4)), False
    nib = sum(bits[i] << i for i in range(4))
    return nib, hamming_enc(nib, cr) == bits

def gray(x):      return x ^ (x >> 1)
def ungray(x):
    y = x
    s = 1
    while (x >> s):
        y ^= x >> s
        s += 1
    return y

# ---------------------------------------------------------------- TX
def encode(payload, sf, cr, has_crc=True, ldro=False):
    """Returns list of chirp symbol values (data part only)."""
    L = len(payload)
    wh = whitening_seq(L)
    nibs = []
    for i, b in enumerate(payload):
        w = b ^ wh[i]
        nibs += [w & 0xF, w >> 4]
    if has_crc:
        c = lora_payload_crc(list(payload))
        nibs += [c & 0xF, (c >> 4) & 0xF, (c >> 8) & 0xF, (c >> 12) & 0xF]
    n0, n1, n2 = L >> 4, L & 0xF, (cr << 1) | int(has_crc)
    chk = header_checksum(n0, n1, n2)
    hdr = [n0, n1, n2, chk >> 4, chk & 0xF]
    syms = []
    # first block: header + sf-2-5 payload nibbles, CR4/8, reduced rate
    sfa = sf - 2
    first = hdr + nibs[:sfa - 5]
    rest = nibs[sfa - 5:]
    first += [0] * (sfa - len(first))
    syms += interleave_block(first, sf, sfa, 4, True)
    sfa2 = sf - 2 if ldro else sf
    while rest:
        blk = rest[:sfa2]; rest = rest[sfa2:]
        blk += [0] * (sfa2 - len(blk))
        syms += interleave_block(blk, sf, sfa2, cr, ldro)
    return syms

def interleave_block(nibs, sf, sfa, cr, reduced):
    cw_len = 4 + cr
    cw = [hamming_enc(n, cr if not (reduced and cr == 4) else 4) for n in nibs]
    out = []
    N = 1 << sf
    for i in range(cw_len):
        row = [cw[(i - j - 1) % sfa][i] for j in range(sfa)]   # MSB-first sfa bits
        v = 0
        for bit in row:
            v = (v << 1) | bit
        if reduced:
            par = sum(row) & 1
            v = (v << 2) | (par << 1)
        out.append((ungray(v) + 1) % N)
    return out

def modulate(payload, sf=7, cr=1, preamble=32, sync=0x12, os=1, ldro=False):
    N = 1 << sf
    parts = [chirp_sym(0, N, os)] * preamble
    parts += [chirp_sym((sync >> 4) * 8, N, os), chirp_sym((sync & 0xF) * 8, N, os)]
    dn = np.conj(upchirp(N, os))
    parts += [dn, dn, dn[: N * os // 4]]
    parts += [chirp_sym(s, N, os) for s in encode(payload, sf, cr, True, ldro)]
    return np.concatenate(parts)

# ---------------------------------------------------------------- RX
def lowpass_decimate(z, fs, f_off, bw, os):
    """Mix f_off to DC, lowpass, decimate to bw*os."""
    D = int(round(fs / (bw * os)))
    n = np.arange(len(z))
    z = z * np.exp(-2j * np.pi * f_off / fs * n).astype(np.complex64)
    taps = 8 * D + 1
    m = np.arange(taps) - (taps - 1) / 2
    fc = 0.6 * bw / fs
    h = np.sinc(2 * fc * m) * np.hamming(taps)
    h /= h.sum()
    y = np.convolve(z, h, mode="same")
    return y[::D].astype(np.complex64)

def dechirp_fft(seg, uc):
    return np.fft.fft(seg * np.conj(uc))

def demod_packet(z1, sf, verbose=False, sym_offset=1):
    """z1: baseband at 1 sample/chip containing one packet. Returns dict or None."""
    N = 1 << sf
    uc = upchirp(N)
    nwin = len(z1) // N
    pk = np.array([np.argmax(np.abs(dechirp_fft(z1[i*N:(i+1)*N], uc))) for i in range(nwin)])
    # find preamble: longest run of equal bins
    best, bi = 0, -1
    i = 0
    while i < nwin:
        j = i
        while j + 1 < nwin and (pk[j+1] - pk[i]) % N in (0, 1, N-1):
            j += 1
        if j - i + 1 > best:
            best, bi = j - i + 1, i
        i = j + 1
    if best < 6:
        return None
    ku = int(np.bincount(pk[bi:bi+best]).argmax())
    # coarse align so preamble bin is ~0 (assume all of it is timing for now)
    t0 = bi * N + ((-ku) % N)  # shifting start right by -ku... see below
    # A window starting tau samples early shows bin -tau; start later by ku chips to remove
    t0 = bi * N - ku if bi * N - ku >= 0 else bi * N - ku + N
    # scan forward for downchirps (dechirp with conj(down)=up)
    kd = None
    for w in range(best + 4):
        s = t0 + w * N
        seg = z1[s:s+N]
        if len(seg) < N:
            break
        Xu = np.abs(np.fft.fft(seg * np.conj(uc)))
        Xd = np.abs(np.fft.fft(seg * uc))
        if Xd.max() > 2 * Xu.max():
            kd = int(Xd.argmax()); sfd = s
            break
    if kd is None:
        return None
    # with alignment t0 the preamble bin is 0: so 0 = c - tau and kd = c + tau  -> c = kd/2
    kdw = kd if kd < N // 2 else kd - N
    c_int = kdw / 2.0           # half-integer possible -> sub-chip timing
    tau = c_int                 # tau relative to t0
    # refine: shift timing by tau (integer part) and CFO by c_int
    shift = int(np.round(tau))
    t0 += shift; sfd += shift
    n = np.arange(len(z1))
    zc = z1 * np.exp(-2j * np.pi * c_int * n / N).astype(np.complex64)
    # fractional CFO from preamble phase progression
    Xs = [np.fft.fft(zc[t0 + k*N: t0 + (k+1)*N] * np.conj(uc)) for k in range(1, max(2, best - 2))]
    ph = [X[0] for X in Xs]
    if len(ph) > 1:
        d = np.angle(np.sum(np.array(ph[1:]) * np.conj(np.array(ph[:-1]))))
        frac = d / (2 * np.pi)
        zc = zc * np.exp(-2j * np.pi * frac * n / N).astype(np.complex64)
    else:
        frac = 0
    # refine sfd: first downchirp window, then the next one; data at sfd + 2.25N
    # Check the window before sfd too (sync words should be before)
    data0 = sfd + 2 * N + N // 4
    # check sync words
    sw = [int(np.argmax(np.abs(dechirp_fft(zc[sfd - (2-k)*N: sfd - (1-k)*N], uc)))) for k in range(2)]
    syms = []
    s = data0
    while s + N <= len(zc):
        X = np.abs(dechirp_fft(zc[s:s+N], uc))
        syms.append((int(np.argmax(X)), float(X.max() / (np.median(X) + 1e-9))))
        s += N
    return dict(preamble_len=best, ku=ku, kd=kd, cfo_bins=c_int + frac, sync=sw, syms=syms,
                start=t0)

def decode_symbols(raw, sf, sym_offset=1, ldro=False, verbose=False):
    N = 1 << sf
    def word(k, reduced):
        v = (k - sym_offset) % N
        if reduced:
            return gray(int(round(v / 4.0)) % (N // 4))
        return gray(v)
    def deinterleave(words, sfa, cw_len):
        bits = [[(w >> (sfa - 1 - j)) & 1 for j in range(sfa)] for w in words]  # MSB-first
        cws = [[0] * cw_len for _ in range(sfa)]
        for i in range(cw_len):
            for j in range(sfa):
                cws[(i - j - 1) % sfa][i] = bits[i][j]
        return cws
    if len(raw) < 8:
        return None
    sfa = sf - 2
    hw = [word(k, True) for k in raw[:8]]
    cws = deinterleave(hw, sfa, 8)
    nibs, okh = [], True
    for cw in cws:
        n, ok = hamming_dec(cw, 4)
        nibs.append(n); okh &= ok
    L = (nibs[0] << 4) | nibs[1]
    cr = nibs[2] >> 1
    has_crc = nibs[2] & 1
    chk = (nibs[3] << 4) | nibs[4]
    hdr_ok = chk == header_checksum(nibs[0], nibs[1], nibs[2])
    out = dict(len=L, cr=cr, crc=has_crc, hdr_ok=hdr_ok, hdr_nibs=nibs[:5])
    if not hdr_ok or cr < 1 or cr > 4:
        return out
    pay = nibs[5:]
    need = 2 * L + (4 if has_crc else 0)
    cw_len = 4 + cr
    sfa2 = sf - 2 if ldro else sf
    k = 8
    while len(pay) < need and k + cw_len <= len(raw):
        words = [word(x, ldro) for x in raw[k:k+cw_len]]
        for cw in deinterleave(words, sfa2, cw_len):
            pay.append(hamming_dec(cw, cr)[0])
        k += cw_len
    if len(pay) < need:
        out["err"] = "truncated"
        return out
    wh = whitening_seq(L)
    data = bytes(((pay[2*i] | (pay[2*i+1] << 4)) ^ wh[i]) for i in range(L))
    out["payload"] = data
    out["nsyms"] = k
    if has_crc:
        c = pay[2*L] | (pay[2*L+1] << 4) | (pay[2*L+2] << 8) | (pay[2*L+3] << 12)
        out["crc_ok"] = c == lora_payload_crc(list(data))
    return out

# ---------------------------------------------------------------- CLI
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file", nargs="?")
    ap.add_argument("--fs", type=float, default=1e6)
    ap.add_argument("--foff", type=float, default=250e3)
    ap.add_argument("--bw", type=float, default=62.5e3)
    ap.add_argument("--sf", type=int, default=7)
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    sf = a.sf
    if a.selftest:
        rng = np.random.default_rng(1)
        for cr in (1, 2, 3, 4):
            for L in (1, 5, 20, 100, 255):
                p = bytes(rng.integers(0, 256, L, dtype=np.uint8))
                x = modulate(p, sf, cr)
                x = np.concatenate([np.zeros(300, np.complex64), x, np.zeros(1000, np.complex64)])
                x = x * np.exp(2j*np.pi*0.0123*np.arange(len(x)))   # CFO
                x = x + 0.05*(rng.standard_normal(len(x)) + 1j*rng.standard_normal(len(x)))
                r = demod_packet(x.astype(np.complex64), sf)
                d = decode_symbols([s for s, _ in r["syms"]], sf)
                ok = d.get("payload") == p and d.get("crc_ok")
                print(f"cr={cr} L={L:3d} {'OK' if ok else 'FAIL'} hdr_ok={d['hdr_ok']}")
        return
    z = np.fromfile(a.file, np.complex64)
    os_ = 4
    zb = lowpass_decimate(z, a.fs, a.foff, a.bw, os_)
    best = None
    for ph in range(os_):
        r = demod_packet(zb[ph::os_], sf)
        if r is None:
            continue
        snr = np.median([q for _, q in r["syms"][:16]]) if r["syms"] else 0
        if best is None or snr > best[0]:
            best = (snr, ph, r)
    if best is None:
        print("no preamble found")
        return
    snr, ph, r = best
    print(f"phase={ph} preamble={r['preamble_len']} ku={r['ku']} kd={r['kd']} cfo={r['cfo_bins']:.2f} bins "
          f"({r['cfo_bins']*a.bw/(1<<sf):.0f} Hz) sync={r['sync']} peakSNR~{20*np.log10(snr):.1f}dB")
    raw = [s for s, _ in r["syms"]]
    print("raw:", raw[:24])
    for off in (1, 0, 2, N_ := 0):
        pass
    for off in (1, 0, -1, 2):
        d = decode_symbols(raw, sf, sym_offset=off)
        print(f"offset {off:+d}:", {k: (v.hex() if isinstance(v, bytes) else v) for k, v in d.items()})
        if d.get("crc_ok"):
            break

if __name__ == "__main__":
    main()
