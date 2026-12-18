// LoRa modulator / streaming demodulator for an SDR front end.
//
// RX: complex samples at fs (e.g. 1 MSPS) with the LoRa channel at +f_off from
// the LO. The receiver mixes the channel to DC, decimates to 4 samples/chip,
// detects preambles on a 1 sample/chip sub-stream, buffers the whole packet,
// then synchronises (STO/CFO from up/down chirps), picks the best of the 4
// sub-sample phases and decodes. Packets are delivered via callback.
//
// TX: chirps are synthesised directly at fs with continuous phase and the same
// +f_off, so no interpolation filter is required.
#pragma once
#include "fft.h"
#include "lora_codec.h"
#include <complex>
#include <functional>
#include <memory>
#include <vector>

namespace lora {

using dsp::cf;

struct RxPacket {
  std::vector<uint8_t> payload;
  bool crc_ok = false;
  int cr = 0;
  float snr_db = 0;       // estimated per-sample SNR in the LoRa bandwidth
  float rssi_dbfs = 0;    // in-channel power relative to ADC full scale
  float cfo_hz = 0;
  double t_start = 0;     // seconds since receiver start (first preamble sample)
  double t_end = 0;
  std::vector<cf> iq;     // the packet at 4 samples/chip, only when Receiver::setCapture(true)
};

// One frame's waveform, generated in pieces (for streaming it to the DAC as it is made).
class ModStream {
public:
  ModStream(const Params& p, double fs, double f_off, const uint8_t* payload, int len);
  size_t totalSamples() const { return total_; }
  // Next samples (unit amplitude); returns how many were written, 0 at the end of the frame.
  size_t read(cf* out, size_t max);
private:
  struct Sym { int v; bool down; double chips; };
  Params p_;
  double fs_, foff_, spc_ = 1;
  std::vector<Sym> syms_;
  size_t total_ = 0;
  size_t sym_ = 0, sample_idx_ = 0;
  double chip_pos_ = 0, prev_u_ = 0;
  bool fresh_ = true;
  std::complex<double> z_{1.0, 0.0}, step_, rot_;
};

class Modulator {
public:
  Modulator(const Params& p, double fs, double f_off);
  // Returns complex baseband (unit amplitude) for a full frame.
  std::vector<cf> modulate(const uint8_t* payload, int len);
  ModStream stream(const uint8_t* payload, int len) const { return ModStream(p_, fs_, foff_, payload, len); }
  double frameSeconds(int len) const;
private:
  Params p_;
  double fs_, foff_;
};

class Receiver {
public:
  using Callback = std::function<void(const RxPacket&)>;
  Receiver(const Params& p, double fs, double f_off, Callback cb);
  ~Receiver();
  // Feed samples (normalised so ADC full scale == 1.0).
  void process(const cf* x, size_t n);
  // Discard any partially received packet (e.g. while transmitting).
  void reset();
  bool busy() const;          // preamble detected, packet in progress
  void setCapture(bool on);   // attach each packet's samples (4/chip) to RxPacket::iq
  float noiseFloorDbfs() const { return noise_dbfs_; }
  uint64_t samplesIn() const { return n_in_; }
private:
  struct Impl;
  std::unique_ptr<Impl> d_;
  float noise_dbfs_ = -100;
  uint64_t n_in_ = 0;
};

// Offline helper: decode a packet from a buffer at 4 samples/chip baseband.
bool demodBuffer(const std::vector<cf>& y4, const Params& p, RxPacket& out);

}  // namespace lora
