// LoRa bit-level codec: whitening, header, CRC, Hamming FEC, diagonal
// interleaver and Gray mapping. Conventions verified against SX126x-based
// MeshCore nodes off-air (see tools/lora_ref.py).
#pragma once
#include <cstdint>
#include <vector>

namespace lora {

struct Params {
  int sf = 7;              // spreading factor 7..12
  int cr = 1;              // coding rate 1..4  (4/5 .. 4/8)
  double bw = 62500.0;     // Hz
  bool crc = true;
  int preamble = 32;       // upchirps before the sync word
  uint8_t sync = 0x12;     // private network sync word
  int ldro = -1;           // -1 auto (symbol time >= 16 ms, as RadioLib/MeshCore), 0 off, 1 on

  int N() const { return 1 << sf; }
  // SF5/SF6 (SX126x/LR11xx only): the header block uses all SF bits per symbol instead of
  // SF-2, and 2 extra symbols follow the SFD -- Semtech's time-on-air formula, which
  // MeshCore's calcMaxPacketMillis() also follows ("6.25 : 4.25").
  bool smallSF() const { return sf < 7; }
  int headerRows() const { return smallSF() ? sf : sf - 2; }
  int extraSyncSymbols() const { return smallSF() ? 2 : 0; }
  bool lowDataRate() const {
    if (ldro >= 0) return ldro != 0;
    return (double)(1 << sf) / bw >= 0.016;
  }
  double symbolTime() const { return (double)(1 << sf) / bw; }
};

// LoRa bandwidths are 500 kHz / 2^k and 125 kHz / {3, 6, 12}; configurations quote them
// rounded (7.8, 10.4, 20.8, 41.7 ...). Return the exact value nearest to hz, which the
// chip timing must use: a 0.1% error is several chips of drift per SF12 symbol.
inline double snapBandwidth(double hz) {
  static const double kBw[] = {7812.5, 125e3 / 12, 15625, 125e3 / 6, 31250, 125e3 / 3, 62500, 125000, 250000, 500000};
  double best = kBw[0];
  for (double b : kBw)
    if ((b > hz ? b - hz : hz - b) < (best > hz ? best - hz : hz - best)) best = b;
  return best;
}

// Encode payload into chirp symbol values (data part: header + payload, no preamble).
std::vector<uint16_t> encode(const uint8_t* payload, int len, const Params& p);

struct HeaderInfo {
  bool ok = false;
  int len = 0, cr = 0;
  bool has_crc = false;
};

// Decode the 8 header symbols (raw FFT bin indices, already CFO/timing corrected).
HeaderInfo decodeHeader(const uint16_t* raw8, const Params& p, std::vector<uint8_t>& leftover_nibbles);

// Number of data symbols (incl. the 8 header symbols) needed for a payload.
int symbolCount(int len, int cr, bool has_crc, const Params& p);

struct DecodeResult {
  bool header_ok = false;
  bool crc_ok = false;
  bool has_crc = false;
  int cr = 0;
  std::vector<uint8_t> payload;
};

// Full decode from raw symbol bins (header + payload).
DecodeResult decode(const std::vector<uint16_t>& raw, const Params& p);

// Exposed for tests
uint16_t payloadCrc(const uint8_t* p, int len);
uint8_t headerChecksum(uint8_t n0, uint8_t n1, uint8_t n2);

}  // namespace lora
