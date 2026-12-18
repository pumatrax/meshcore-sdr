// AD9361 (LibreSDR / Pluto-style) front end via libiio.
// Works both on the device itself ("local:") and remotely ("ip:192.168.99.1").
#pragma once
#include <functional>
#include <complex>
#include <mutex>
#include <cstdint>
#include <string>
#include <vector>

struct iio_context;
struct iio_device;
struct iio_channel;
struct iio_buffer;

namespace sdr {

using cf = std::complex<float>;

struct SdrConfig {
  std::string uri = "local:";
  double sample_rate = 1e6;      // shared RX/TX baseband rate (SDRRadio picks it per LoRa bandwidth)
  double if_offset = 250e3;      // LoRa channel sits this far above the LOs (keeps it off DC / LO leakage)
  double rf_bandwidth = 500e3;   // analog filter bandwidth
  double rx_gain_db = -100;      // manual RX gain 0..73 dB; < -50 selects slow_attack AGC (default)
  std::string rx_port = "A_BALANCED";
  std::string tx_port = "A";
  size_t rx_block = 16384;       // samples per RX refill (16 ms at 1 MSPS)
  unsigned kernel_buffers = 0;   // RX DMA blocks queued in the kernel (0 = libiio default, 4);
                                 // fewer means less stale data to drop after a retune
};

class SdrDevice {
public:
  ~SdrDevice();
  bool open(const SdrConfig& cfg, std::string& err);
  void close();

  bool setFrequency(double channel_hz);          // tunes RX and TX LOs to channel - if_offset
  // Change the baseband plan at runtime (follow with setFrequency: the LO depends on if_offset).
  bool setSampleRate(double fs, double if_offset, double rf_bandwidth);
  bool setTxAttenuation(double atten_db);        // 0 (max power) .. 89.75
  bool setRxGain(double gain_db);                // < -50 selects the AD9361's slow-attack AGC
  bool rxAgc() const { return agc_; }
  double rxGain() const { return rx_gain_; }     // manual gain setting (meaningless while rxAgc())
  double readRxGain();                           // gain the AD9361 is using right now (AGC or manual)
  bool txLoPower(bool on);

  // Blocking read of one block; returns false on error. Samples scaled to +-1.0 full scale.
  bool readBlock(std::vector<cf>& out);
  // Make a new RX buffer, after another program took the RX stream and reads fail.
  bool reopenRx();
  // Blocking transmit of a complete waveform (amplitude <= 1.0); returns after it has left the DAC.
  // on_wave_end (optional) runs as soon as the last sample of the waveform is out, before the
  // trailing silence and buffer teardown.
  bool transmit(const std::vector<cf>& wave, const std::function<void()>& on_wave_end = {});
  // Streaming transmit: gen(dst, max) writes up to max samples (amplitude <= 1.0) and returns how
  // many, 0 at the end of the frame. Samples go to the DAC in ~16 ms blocks as they are made, so
  // the frame starts on air within a few ms whatever its length. on_wave_end as for transmit().
  bool transmitStream(const std::function<size_t(cf*, size_t)>& gen, const std::function<void()>& on_wave_end = {});

  // AD9361 reference clock the driver assumes (Hz, nominally 40 MHz): the XO correction.
  long long xoCorrection();
  bool setXoCorrection(long long hz);

  float temperatureC();                          // Zynq XADC die temperature, NAN if unavailable

  // Read back the AD9361 settings this class owns (LOs, sample rate, bandwidth, ports,
  // gains) and rewrite any that something else changed, e.g. another program retuning
  // the radio. Call while not transmitting. Returns a description of what was restored,
  // or an empty string.
  std::string enforceSettings();
  const SdrConfig& config() const { return cfg_; }
  const std::string& hwModel() const { return hw_model_; }

private:
  SdrConfig cfg_;
  iio_context* rx_ctx_ = nullptr;
  iio_context* tx_ctx_ = nullptr;
  iio_device* rx_dev_ = nullptr;
  iio_device* tx_dev_ = nullptr;
  iio_device* phy_tx_ = nullptr;   // ad9361-phy in the TX context (attribute writes)
  iio_buffer* rx_buf_ = nullptr;
  std::vector<iio_channel*> rx_ch_, tx_ch_;
  double rx_gain_ = 0;
  bool agc_ = false;               // not NaN in rx_gain_: the ARM build uses -ffast-math, which drops isnan()
  long long lo_hz_ = 0;            // last LO set by setFrequency (0 = not yet)
  double tx_atten_db_ = 30;
  std::string hw_model_;
  std::recursive_mutex attr_mu_;   // AD9361 attribute access from several threads
  bool applyBase();                // rates, bandwidths, ports
};

}  // namespace sdr
