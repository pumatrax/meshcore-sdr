// loratool: exercise the C++ LoRa modem.
//   loratool loopback [sf] [cr]          synthetic round-trip with noise/CFO
//   loratool decode <file.cs16> [fs] [foff] [sf] [bw]   stream-decode a capture
//   loratool txfile <out.cs16> <hex payload> [fs] [foff] [sf] [bw]
#include "dsp/lora_modem.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

using namespace lora;

static void printPkt(const RxPacket& p) {
  printf("%9.3fs  len=%3zu CR4/%d CRC %s  SNR %5.1f dB  RSSI %6.1f dBFS  CFO %+6.0f Hz  ",
         p.t_start, p.payload.size(), 4 + p.cr, p.crc_ok ? "OK " : "BAD", p.snr_db, p.rssi_dbfs, p.cfo_hz);
  for (size_t i = 0; i < p.payload.size() && i < 16; i++) printf("%02x", p.payload[i]);
  printf("%s\n", p.payload.size() > 16 ? "..." : "");
}

static int loopback(int sf, int cr) {
  Params p; p.sf = sf; p.cr = cr; p.preamble = sf <= 8 ? 32 : 16;
  // LT_BW in kHz (default 62.5); same sample plan as SDRRadio: fs = 4*BW*ceil(1e6/(4*BW)), IF = fs/4
  p.bw = snapBandwidth(getenv("LT_BW") ? atof(getenv("LT_BW")) * 1e3 : 62500);
  const double chip4 = 4 * p.bw;
  double fs = chip4 * std::ceil(1e6 / chip4 - 1e-9), foff = fs / 4;
  const int npk = getenv("LT_N") ? atoi(getenv("LT_N")) : 30;
  const int maxlen = getenv("LT_MAXLEN") ? atoi(getenv("LT_MAXLEN")) : 200;
  // CFO up to +-5 kHz, but within +-BW/4 (narrow modes need a TCXO-class reference anyway)
  const double cfo_max = std::min(5000.0, p.bw / 4);
  std::mt19937 rng(42);
  std::normal_distribution<float> g(0, 1);
  int ok = 0, total = 0;
  std::vector<std::vector<uint8_t>> sent;
  std::vector<double> cfos;
  std::vector<RxPacket> got;
  Receiver rx(p, fs, foff, [&](const RxPacket& pk) { got.push_back(pk); });
  Modulator mod(p, fs, foff);
  const float amp = 0.3f;
  const float noise = getenv("LT_NOISE") ? (float)atof(getenv("LT_NOISE")) : 0.15f;
  const bool zero_cfo = getenv("LT_NOCFO") != nullptr;
  std::vector<cf> gap(20000);
  for (int t = 0; t < npk; t++) {
    int len = 1 + (int)(rng() % maxlen);
    std::vector<uint8_t> pl(len);
    for (auto& b : pl) b = (uint8_t)rng();
    sent.push_back(pl);
    auto w = mod.modulate(pl.data(), len);
    double cfo = zero_cfo ? 0.0 : ((int)(rng() % 2001) - 1000) / 1000.0 * cfo_max;
    cfos.push_back(cfo);
    for (size_t i = 0; i < w.size(); i++) {
      double ph = 2 * M_PI * cfo * i / fs;
      w[i] = w[i] * amp * cf((float)cos(ph), (float)sin(ph)) + noise * cf(g(rng), g(rng));
    }
    for (auto& v : gap) v = noise * cf(g(rng), g(rng));
    rx.process(gap.data(), gap.size());
    rx.process(w.data(), w.size());
  }
  const double air = (p.preamble + 12.25 + 2.0 * (maxlen + 8) * 8 / sf) * p.symbolTime();   // generous airtime bound
  const int tail_blocks = (int)std::ceil((air + 0.5) * fs / gap.size());
  for (int k = 0; k < tail_blocks; k++) {   // tail long enough for the last packet to complete
    for (auto& v : gap) v = noise * cf(g(rng), g(rng));
    rx.process(gap.data(), gap.size());
  }
  for (size_t i = 0; i < sent.size(); i++) {
    total++;
    bool found = false;
    for (auto& pk : got) if (pk.crc_ok && pk.payload == sent[i]) found = true;
    ok += found;
    if (!found && getenv("LT_DEBUG")) {
      printf("  lost #%zu len=%zu cfo=%+.0f Hz (%+.2f bins)", i, sent[i].size(), cfos[i], cfos[i] / (p.bw / p.N()));
      for (auto& pk : got) if (pk.payload.size() == sent[i].size()) printf("  [rx crc=%d cfo_est=%+.0f]", pk.crc_ok, pk.cfo_hz);
      printf("\n");
    }
  }
  printf("BW %.3f kHz (%.3f MSPS) SF%d CR4/%d: %d/%d packets recovered (%zu callbacks)", p.bw / 1e3, fs / 1e6, sf, 4 + cr, ok, total, got.size());
  if (!got.empty()) printf(", SNR est %.1f dB", got[0].snr_db);
  printf("\n");
  return ok == total ? 0 : 1;
}

static int decodeFile(const char* fn, double fs, double foff, int sf, double bw) {
  FILE* f = fopen(fn, "rb");
  if (!f) { perror(fn); return 1; }
  Params p; p.sf = sf; p.bw = bw;
  int n = 0, good = 0;
  Receiver rx(p, fs, foff, [&](const RxPacket& pk) { printPkt(pk); n++; good += pk.crc_ok; });
  std::vector<int16_t> raw(2 * 65536);
  std::vector<cf> x(65536);
  auto t0 = std::chrono::steady_clock::now();
  size_t total = 0;
  while (true) {
    size_t r = fread(raw.data(), 4, 65536, f);
    if (r == 0) break;
    for (size_t i = 0; i < r; i++) x[i] = cf(raw[2 * i] / 2048.0f, raw[2 * i + 1] / 2048.0f);
    rx.process(x.data(), r);
    total += r;
  }
  fclose(f);
  double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  printf("\n%d packets (%d CRC OK). Processed %.1f s of signal in %.2f s (%.1fx real time). noise %.1f dBFS\n",
         n, good, total / fs, el, total / fs / el, rx.noiseFloorDbfs());
  return 0;
}

static int txFile(const char* fn, const char* hex, double fs, double foff, int sf, double bw) {
  Params p; p.sf = sf; p.bw = bw; p.preamble = sf <= 8 ? 32 : 16;
  std::vector<uint8_t> pl;
  for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) pl.push_back((uint8_t)strtol(std::string(hex + i, 2).c_str(), nullptr, 16));
  Modulator mod(p, fs, foff);
  auto w = mod.modulate(pl.data(), (int)pl.size());
  FILE* f = fopen(fn, "wb");
  const float amp = getenv("LT_AMP") ? (float)atof(getenv("LT_AMP")) : 16000.0f;   // DAC is 16-bit, -6 dBFS default
  const int16_t zero[2] = {0, 0};
  for (int i = 0; i < (int)(fs * 0.005); i++) fwrite(zero, 2, 2, f);           // 5 ms lead-in
  for (auto& v : w) { int16_t s[2] = {(int16_t)(v.real() * amp), (int16_t)(v.imag() * amp)}; fwrite(s, 2, 2, f); }
  for (int i = 0; i < (int)(fs * 0.020); i++) fwrite(zero, 2, 2, f);           // 20 ms tail of silence
  fclose(f);
  printf("%zu samples (%.1f ms)\n", w.size(), w.size() / fs * 1e3);
  return 0;
}

int main(int argc, char** argv) {
  if (argc < 2) { fprintf(stderr, "usage: see source\n"); return 2; }
  std::string cmd = argv[1];
  if (cmd == "loopback") {
    int rc = 0;
    if (argc > 2) return loopback(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 1);
    for (int sf = 5; sf <= 12; sf++) rc |= loopback(sf, sf % 4 + 1);
    return rc;
  }
  if (cmd == "decode" && argc > 2)
    return decodeFile(argv[2], argc > 3 ? atof(argv[3]) : 1e6, argc > 4 ? atof(argv[4]) : 250e3,
                      argc > 5 ? atoi(argv[5]) : 7, argc > 6 ? atof(argv[6]) : 62500);
  if (cmd == "txfile" && argc > 3)
    return txFile(argv[2], argv[3], argc > 4 ? atof(argv[4]) : 1e6, argc > 5 ? atof(argv[5]) : 250e3,
                  argc > 6 ? atoi(argv[6]) : 7, argc > 7 ? atof(argv[7]) : 62500);
  fprintf(stderr, "bad args\n");
  return 2;
}
