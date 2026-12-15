#include "lora_codec.h"
#include <cmath>

namespace lora {

static void whitening(uint8_t* seq, int n) {
  uint8_t s = 0xFF;
  for (int i = 0; i < n; i++) {
    seq[i] = s;
    uint8_t b = ((s >> 7) ^ (s >> 5) ^ (s >> 4) ^ (s >> 3)) & 1;
    s = (uint8_t)((s << 1) | b);
  }
}

static uint16_t crc16(const uint8_t* d, int n) {
  uint16_t crc = 0;
  for (int i = 0; i < n; i++) {
    crc ^= (uint16_t)d[i] << 8;
    for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
  }
  return crc;
}

uint16_t payloadCrc(const uint8_t* p, int len) {
  if (len < 2) return 0;
  uint16_t c = crc16(p, len - 2);
  return c ^ p[len - 1] ^ ((uint16_t)p[len - 2] << 8);
}

uint8_t headerChecksum(uint8_t n0, uint8_t n1, uint8_t n2) {
  auto b = [](uint8_t x, int i) { return (x >> i) & 1; };
  int c4 = b(n0,3) ^ b(n0,2) ^ b(n0,1) ^ b(n0,0);
  int c3 = b(n0,3) ^ b(n1,3) ^ b(n1,2) ^ b(n1,1) ^ b(n2,0);
  int c2 = b(n0,2) ^ b(n1,3) ^ b(n1,0) ^ b(n2,3) ^ b(n2,1);
  int c1 = b(n0,1) ^ b(n1,2) ^ b(n1,0) ^ b(n2,2) ^ b(n2,1) ^ b(n2,0);
  int c0 = b(n0,0) ^ b(n1,1) ^ b(n2,3) ^ b(n2,2) ^ b(n2,1) ^ b(n2,0);
  return (uint8_t)((c4 << 4) | (c3 << 3) | (c2 << 2) | (c1 << 1) | c0);
}

// codeword as bit array, MSB first: [d0 d1 d2 d3 p0 p1 p2 p3] (d0 = nibble LSB)
static int hammingEnc(uint8_t nib, int cr, uint8_t* bits) {
  int d[4]; for (int i = 0; i < 4; i++) d[i] = (nib >> i) & 1;
  for (int i = 0; i < 4; i++) bits[i] = (uint8_t)d[i];
  if (cr == 1) { bits[4] = (uint8_t)(d[0] ^ d[1] ^ d[2] ^ d[3]); return 5; }
  uint8_t par[4] = {(uint8_t)(d[0] ^ d[1] ^ d[2]), (uint8_t)(d[1] ^ d[2] ^ d[3]),
                    (uint8_t)(d[0] ^ d[1] ^ d[3]), (uint8_t)(d[0] ^ d[2] ^ d[3])};
  for (int i = 0; i < cr; i++) bits[4 + i] = par[i];
  return 4 + cr;
}

static uint8_t hammingDec(const uint8_t* bits, int cr, bool* ok) {
  int n = 4 + cr;
  auto nibOf = [](const uint8_t* b) { return (uint8_t)(b[0] | (b[1] << 1) | (b[2] << 2) | (b[3] << 3)); };
  uint8_t ref[8];
  uint8_t nib = nibOf(bits);
  hammingEnc(nib, cr, ref);
  bool clean = true;
  for (int i = 0; i < n; i++) if (ref[i] != bits[i]) { clean = false; break; }
  if (clean) { if (ok) *ok = true; return nib; }
  if (cr >= 3) {  // single-bit correction
    uint8_t t[8];
    for (int f = 0; f < n; f++) {
      for (int i = 0; i < n; i++) t[i] = bits[i];
      t[f] ^= 1;
      uint8_t cand = nibOf(t);
      hammingEnc(cand, cr, ref);
      bool m = true;
      for (int i = 0; i < n; i++) if (ref[i] != t[i]) { m = false; break; }
      if (m) { if (ok) *ok = true; return cand; }
    }
  }
  if (ok) *ok = false;
  return nib;
}

static inline uint32_t gray(uint32_t x) { return x ^ (x >> 1); }
static inline uint32_t ungray(uint32_t x) { uint32_t y = x; while (x >>= 1) y ^= x; return y; }

// Interleave one block of sfa codewords (each cw_len bits) into cw_len symbols.
static void interleaveBlock(const uint8_t* nibs, int sfa, int cr, bool reduced, int sf, std::vector<uint16_t>& out) {
  int cw_len = 4 + cr;
  uint8_t cw[12][8];
  for (int i = 0; i < sfa; i++) hammingEnc(nibs[i], cr, cw[i]);
  uint32_t N = 1u << sf;
  for (int i = 0; i < cw_len; i++) {
    uint32_t v = 0; int par = 0;
    for (int j = 0; j < sfa; j++) {
      int bit = cw[((i - j - 1) % sfa + sfa) % sfa][i];
      v = (v << 1) | (uint32_t)bit; par ^= bit;
    }
    if (reduced) v = (v << 2) | ((uint32_t)par << 1);
    out.push_back((uint16_t)((ungray(v) + 1) % N));
  }
}

// Deinterleave cw_len symbol words (sfa bits each) into sfa codewords.
static void deinterleaveBlock(const uint32_t* words, int sfa, int cw_len, uint8_t cws[12][8]) {
  for (int i = 0; i < cw_len; i++)
    for (int j = 0; j < sfa; j++) {
      int bit = (words[i] >> (sfa - 1 - j)) & 1;
      cws[((i - j - 1) % sfa + sfa) % sfa][i] = (uint8_t)bit;
    }
}

static inline uint32_t symWord(uint16_t raw, bool reduced, int sf) {
  uint32_t N = 1u << sf;
  uint32_t v = (raw + N - 1) % N;
  if (reduced) return gray((uint32_t)std::lround(v / 4.0) % (N / 4));
  return gray(v);
}

std::vector<uint16_t> encode(const uint8_t* payload, int len, const Params& p) {
  std::vector<uint8_t> nibs;
  uint8_t wh[256];
  whitening(wh, len);
  for (int i = 0; i < len; i++) {
    uint8_t w = payload[i] ^ wh[i];
    nibs.push_back(w & 0xF); nibs.push_back(w >> 4);
  }
  if (p.crc) {
    uint16_t c = payloadCrc(payload, len);
    for (int k = 0; k < 4; k++) nibs.push_back((c >> (4 * k)) & 0xF);
  }
  uint8_t n0 = (uint8_t)(len >> 4), n1 = (uint8_t)(len & 0xF), n2 = (uint8_t)((p.cr << 1) | (p.crc ? 1 : 0));
  uint8_t chk = headerChecksum(n0, n1, n2);
  int sfa = p.headerRows();
  std::vector<uint8_t> first = {n0, n1, n2, (uint8_t)(chk >> 4), (uint8_t)(chk & 0xF)};
  size_t k = 0;
  while ((int)first.size() < sfa && k < nibs.size()) first.push_back(nibs[k++]);
  while ((int)first.size() < sfa) first.push_back(0);
  std::vector<uint16_t> out;
  interleaveBlock(first.data(), sfa, 4, !p.smallSF(), p.sf, out);
  bool ldro = p.lowDataRate();
  int sfa2 = ldro ? p.sf - 2 : p.sf;
  while (k < nibs.size()) {
    uint8_t blk[12] = {0};
    for (int i = 0; i < sfa2 && k < nibs.size(); i++) blk[i] = nibs[k++];
    interleaveBlock(blk, sfa2, p.cr, ldro, p.sf, out);
  }
  return out;
}

HeaderInfo decodeHeader(const uint16_t* raw8, const Params& p, std::vector<uint8_t>& leftover) {
  HeaderInfo h;
  int sfa = p.headerRows();
  uint32_t words[8];
  for (int i = 0; i < 8; i++) words[i] = symWord(raw8[i], !p.smallSF(), p.sf);
  uint8_t cws[12][8];
  deinterleaveBlock(words, sfa, 8, cws);
  uint8_t nib[12];
  for (int i = 0; i < sfa; i++) nib[i] = hammingDec(cws[i], 4, nullptr);
  uint8_t chk = (uint8_t)((nib[3] << 4) | nib[4]);
  h.len = (nib[0] << 4) | nib[1];
  h.cr = nib[2] >> 1;
  h.has_crc = nib[2] & 1;
  h.ok = chk == headerChecksum(nib[0], nib[1], nib[2]) && h.cr >= 1 && h.cr <= 4 && h.len > 0;
  leftover.assign(nib + 5, nib + sfa);
  return h;
}

int symbolCount(int len, int cr, bool has_crc, const Params& p) {
  int nibbles = 2 * len + (has_crc ? 4 : 0) - (p.headerRows() - 5);
  if (nibbles < 0) nibbles = 0;
  int sfa2 = p.lowDataRate() ? p.sf - 2 : p.sf;
  int blocks = (nibbles + sfa2 - 1) / sfa2;
  return 8 + blocks * (4 + cr);
}

DecodeResult decode(const std::vector<uint16_t>& raw, const Params& p) {
  DecodeResult r;
  if (raw.size() < 8) return r;
  std::vector<uint8_t> nibs;
  HeaderInfo h = decodeHeader(raw.data(), p, nibs);
  if (!h.ok) return r;
  r.header_ok = true; r.cr = h.cr; r.has_crc = h.has_crc;
  int need = 2 * h.len + (h.has_crc ? 4 : 0);
  bool ldro = p.lowDataRate();
  int sfa2 = ldro ? p.sf - 2 : p.sf, cw_len = 4 + h.cr;
  size_t k = 8;
  while ((int)nibs.size() < need && k + cw_len <= raw.size()) {
    uint32_t words[8];
    for (int i = 0; i < cw_len; i++) words[i] = symWord(raw[k + i], ldro, p.sf);
    uint8_t cws[12][8];
    deinterleaveBlock(words, sfa2, cw_len, cws);
    for (int i = 0; i < sfa2; i++) nibs.push_back(hammingDec(cws[i], h.cr, nullptr));
    k += cw_len;
  }
  if ((int)nibs.size() < need) return r;
  uint8_t wh[256];
  whitening(wh, h.len);
  r.payload.resize(h.len);
  for (int i = 0; i < h.len; i++) r.payload[i] = (uint8_t)((nibs[2 * i] | (nibs[2 * i + 1] << 4)) ^ wh[i]);
  if (h.has_crc) {
    uint16_t c = (uint16_t)(nibs[2 * h.len] | (nibs[2 * h.len + 1] << 4) | (nibs[2 * h.len + 2] << 8) | (nibs[2 * h.len + 3] << 12));
    r.crc_ok = c == payloadCrc(r.payload.data(), h.len);
  } else {
    r.crc_ok = true;
  }
  return r;
}

}  // namespace lora
