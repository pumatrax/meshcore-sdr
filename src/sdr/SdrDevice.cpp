#include "SdrDevice.h"
#include <iio.h>
#ifdef HAVE_LIBAD9361
#include <ad9361.h>
#endif
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>

namespace sdr {

static iio_channel* phyChan(iio_device* phy, const char* id, bool out) {
  return phy ? iio_device_find_channel(phy, id, out) : nullptr;
}
static bool wrLL(iio_channel* ch, const char* attr, long long v) {
  return ch && iio_channel_attr_write_longlong(ch, attr, v) == 0;
}
static bool wrStr(iio_channel* ch, const char* attr, const std::string& v) {
  return ch && iio_channel_attr_write(ch, attr, v.c_str()) >= 0;
}
static bool wrDbl(iio_channel* ch, const char* attr, double v) {
  return ch && iio_channel_attr_write_double(ch, attr, v) == 0;
}
static bool rdLL(iio_channel* ch, const char* attr, long long& v) {
  return ch && iio_channel_attr_read_longlong(ch, attr, &v) == 0;
}
static bool rdDbl(iio_channel* ch, const char* attr, double& v) {
  return ch && iio_channel_attr_read_double(ch, attr, &v) == 0;
}
static bool rdStr(iio_channel* ch, const char* attr, std::string& v) {
  char b[64];
  if (!ch || iio_channel_attr_read(ch, attr, b, sizeof b) <= 0) return false;
  v = b;
  while (!v.empty() && (v.back() == '\n' || v.back() == ' ')) v.pop_back();
  return true;
}

SdrDevice::~SdrDevice() { close(); }

void SdrDevice::close() {
  if (rx_buf_) { iio_buffer_destroy(rx_buf_); rx_buf_ = nullptr; }
  if (tx_ctx_) { txLoPower(false); }
  if (rx_ctx_) { iio_context_destroy(rx_ctx_); rx_ctx_ = nullptr; }
  if (tx_ctx_) { iio_context_destroy(tx_ctx_); tx_ctx_ = nullptr; }
  rx_dev_ = tx_dev_ = phy_tx_ = nullptr;
  rx_ch_.clear(); tx_ch_.clear();
}

bool SdrDevice::open(const SdrConfig& cfg, std::string& err) {
  close();
  cfg_ = cfg;
  rx_ctx_ = iio_create_context_from_uri(cfg.uri.c_str());
  tx_ctx_ = iio_create_context_from_uri(cfg.uri.c_str());
  if (!rx_ctx_ || !tx_ctx_) { err = "cannot open IIO context " + cfg.uri; close(); return false; }
  const char* model = iio_context_get_attr_value(rx_ctx_, "hw_model");
  hw_model_ = model ? model : "unknown";

  iio_device* phy = iio_context_find_device(tx_ctx_, "ad9361-phy");
  rx_dev_ = iio_context_find_device(rx_ctx_, "cf-ad9361-lpc");
  tx_dev_ = iio_context_find_device(tx_ctx_, "cf-ad9361-dds-core-lpc");
  if (!phy || !rx_dev_ || !tx_dev_) { err = "AD9361 devices not found"; close(); return false; }
  phy_tx_ = phy;

  if (!applyBase()) { err = "failed to configure AD9361 rates/ports"; close(); return false; }
  setRxGain(cfg.rx_gain_db);
  setTxAttenuation(30);   // conservative until MeshCore sets the power
  // The RX LO can come up powered down on some LibreSDR firmware: force it on.
  wrLL(phyChan(phy, "altvoltage0", true), "powerdown", 0);
  txLoPower(false);

  // Silence the DDS tone generators so only DMA data reaches the DAC.
  for (int i = 0; i < 8; i++) {
    char name[16]; snprintf(name, sizeof name, "altvoltage%d", i);
    iio_channel* d = iio_device_find_channel(tx_dev_, name, true);
    if (d) wrDbl(d, "scale", 0.0);
  }

  for (const char* n : {"voltage0", "voltage1"}) {
    iio_channel* c = iio_device_find_channel(rx_dev_, n, false);
    iio_channel* t = iio_device_find_channel(tx_dev_, n, true);
    if (!c || !t) { err = "IQ channels not found"; close(); return false; }
    iio_channel_enable(c); rx_ch_.push_back(c);
    iio_channel_enable(t); tx_ch_.push_back(t);
  }
  if (cfg.kernel_buffers) iio_device_set_kernel_buffers_count(rx_dev_, cfg.kernel_buffers);
  rx_buf_ = iio_device_create_buffer(rx_dev_, cfg.rx_block, false);
  if (!rx_buf_) { err = "cannot create RX buffer"; close(); return false; }
  return true;
}

// Maia SDR (Tezuka) turns its spectrometer frame rate into "FFTs per frame" for the sample
// rate in use when the rate is set through its API. A rate change made here behind its
// back leaves that count stale (e.g. ~0.5 frames/s at 1 MSPS), which also slows Tezuka's
// Spectrum pages. Re-send the requested frame rate so Maia recomputes it. On the device only.
static void maiaFollowRate(const std::string& uri) {
  if (uri != "local:" || access("/usr/bin/maia-httpd", X_OK) != 0) return;
  int fps = 20;
  if (FILE* f = fopen("/tmp/spectro_fps", "r")) {   // the dashboard's chosen rate
    int v;
    if (fscanf(f, "%d", &v) == 1 && v > 0 && v <= 1000) fps = v;
    fclose(f);
  }
  char cmd[320];
  snprintf(cmd, sizeof cmd,
           "(sleep 1; curl -s -m 3 -o /dev/null -X PATCH http://localhost/api/spectrometer "
           "-H 'Content-Type: application/json' -d '{\"output_sampling_frequency\": %d}') >/dev/null 2>&1 &", fps);
  if (system(cmd) != 0) {}
}

bool SdrDevice::applyBase() {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  iio_channel* rxc = phyChan(phy_tx_, "voltage0", false);
  iio_channel* txc = phyChan(phy_tx_, "voltage0", true);
  bool ok = false;
#ifdef HAVE_LIBAD9361
  // Below ~2.08 MSPS the AD9361 needs its FIR decimating/interpolating by 4. ADI's helper
  // designs and loads a suitable FIR for any rate (as GNU Radio / SoapyPlutoSDR do); firmware
  // such as Tezuka boots with the FIR off, where a plain write of 1 MSPS is rejected.
  ok = ad9361_set_bb_rate(phy_tx_, (unsigned long)cfg_.sample_rate) == 0;
#endif
  if (!ok) ok = wrLL(rxc, "sampling_frequency", (long long)cfg_.sample_rate);
  ok &= wrLL(rxc, "rf_bandwidth", (long long)cfg_.rf_bandwidth);
  ok &= wrLL(txc, "rf_bandwidth", (long long)cfg_.rf_bandwidth);
  ok &= wrStr(rxc, "rf_port_select", cfg_.rx_port);
  ok &= wrStr(txc, "rf_port_select", cfg_.tx_port);
  maiaFollowRate(cfg_.uri);
  return ok;
}

bool SdrDevice::setSampleRate(double fs, double if_offset, double rf_bandwidth) {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  cfg_.sample_rate = fs;
  cfg_.if_offset = if_offset;
  cfg_.rf_bandwidth = rf_bandwidth;
  return applyBase();
}

std::string SdrDevice::enforceSettings() {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  if (!phy_tx_) return "";
  iio_channel* rxc = phyChan(phy_tx_, "voltage0", false);
  iio_channel* txc = phyChan(phy_tx_, "voltage0", true);
  iio_channel* rxlo = phyChan(phy_tx_, "altvoltage0", true);
  iio_channel* txlo = phyChan(phy_tx_, "altvoltage1", true);
  std::string what;
  long long v;
  double g;
  std::string str;
  // Unreadable attributes are skipped rather than "fixed": only restore what is known to differ.
  bool base = false;
  if (rdLL(rxc, "sampling_frequency", v) && std::llabs(v - (long long)cfg_.sample_rate) > 10) { what += " sample-rate"; base = true; }
  if (rdLL(rxc, "rf_bandwidth", v) && std::llabs(v - (long long)cfg_.rf_bandwidth) > 1000) { what += " rx-bw"; base = true; }
  if (rdLL(txc, "rf_bandwidth", v) && std::llabs(v - (long long)cfg_.rf_bandwidth) > 1000) { what += " tx-bw"; base = true; }
  if (rdStr(rxc, "rf_port_select", str) && str != cfg_.rx_port) { what += " rx-port"; base = true; }
  if (rdStr(txc, "rf_port_select", str) && str != cfg_.tx_port) { what += " tx-port"; base = true; }
  if (base) applyBase();
  if (lo_hz_) {
    if ((rdLL(rxlo, "frequency", v) && std::llabs(v - lo_hz_) > 100) ||
        (rdLL(txlo, "frequency", v) && std::llabs(v - lo_hz_) > 100)) {
      what += " lo";
      wrLL(rxlo, "frequency", lo_hz_);
      wrLL(txlo, "frequency", lo_hz_);
    }
  }
  if (rdLL(rxlo, "powerdown", v) && v != 0) { what += " rx-lo-off"; wrLL(rxlo, "powerdown", 0); }
  if (rdStr(rxc, "gain_control_mode", str)) {
    bool want_agc = agc_;
    if (want_agc ? str != "slow_attack"
                 : (str != "manual" || (rdDbl(rxc, "hardwaregain", g) && std::fabs(g - rx_gain_) > 0.6))) {
      what += " rx-gain";
      setRxGain(want_agc ? -100 : rx_gain_);
    }
  }
  if (rdDbl(txc, "hardwaregain", g) && std::fabs(-g - tx_atten_db_) > 0.3) {
    what += " tx-atten";
    setTxAttenuation(tx_atten_db_);
  }
  return what;
}

bool SdrDevice::setFrequency(double channel_hz) {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  long long lo = (long long)std::llround(channel_hz - cfg_.if_offset);
  lo_hz_ = lo;
  bool ok = wrLL(phyChan(phy_tx_, "altvoltage0", true), "frequency", lo);
  ok &= wrLL(phyChan(phy_tx_, "altvoltage1", true), "frequency", lo);
  wrLL(phyChan(phy_tx_, "altvoltage0", true), "powerdown", 0);
  return ok;
}

bool SdrDevice::setTxAttenuation(double atten_db) {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  if (atten_db < 0) atten_db = 0;
  if (atten_db > 89.75) atten_db = 89.75;
  atten_db = std::round(atten_db * 4) / 4;   // 0.25 dB steps
  tx_atten_db_ = atten_db;
  return wrDbl(phyChan(phy_tx_, "voltage0", true), "hardwaregain", -atten_db);
}

bool SdrDevice::setRxGain(double gain_db) {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  iio_channel* rxc = phyChan(phy_tx_, "voltage0", false);
  if (gain_db < -50) {
    agc_ = true;
    return wrStr(rxc, "gain_control_mode", "slow_attack");
  }
  if (!(gain_db <= 73)) gain_db = 73;
  if (gain_db < -1) gain_db = -1;
  agc_ = false;
  rx_gain_ = gain_db;
  return wrStr(rxc, "gain_control_mode", "manual") && wrDbl(rxc, "hardwaregain", gain_db);
}

double SdrDevice::readRxGain() {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  double g;
  if (rdDbl(phyChan(phy_tx_, "voltage0", false), "hardwaregain", g)) return g;
  return agc_ ? 60 : rx_gain_;
}

bool SdrDevice::txLoPower(bool on) {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  return wrLL(phyChan(phy_tx_, "altvoltage1", true), "powerdown", on ? 0 : 1);
}

long long SdrDevice::xoCorrection() {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  long long v = 0;
  if (!phy_tx_ || iio_device_attr_read_longlong(phy_tx_, "xo_correction", &v) < 0) return 0;
  return v;
}

bool SdrDevice::setXoCorrection(long long hz) {
  std::lock_guard<std::recursive_mutex> lk(attr_mu_);
  return phy_tx_ && iio_device_attr_write_longlong(phy_tx_, "xo_correction", hz) >= 0;
}

bool SdrDevice::readBlock(std::vector<cf>& out) {
  if (!rx_buf_) return false;
  ssize_t n = iio_buffer_refill(rx_buf_);
  if (n < 0) return false;
  const int16_t* p = (const int16_t*)iio_buffer_start(rx_buf_);
  const int16_t* e = (const int16_t*)iio_buffer_end(rx_buf_);
  size_t ns = (size_t)(e - p) / 2;
  out.resize(ns);
  const float k = 1.0f / 2048.0f;   // 12-bit ADC, sign-extended
  for (size_t i = 0; i < ns; i++) out[i] = cf(p[2 * i] * k, p[2 * i + 1] * k);
  return true;
}

bool SdrDevice::transmit(const std::vector<cf>& wave) {
  // pad with silence so the end of the frame has left the DAC before the buffer is torn down
  const size_t pad = (size_t)(cfg_.sample_rate * 0.03);
  const size_t n = wave.size() + pad;
  iio_buffer* b = iio_device_create_buffer(tx_dev_, n, false);
  if (!b) return false;
  int16_t* p = (int16_t*)iio_buffer_start(b);
  const float k = 0.7f * 32767.0f;   // DAC takes 16-bit samples (12 MSBs used); keep ~3 dB headroom
  for (size_t i = 0; i < wave.size(); i++) {
    p[2 * i] = (int16_t)std::lround(wave[i].real() * k);
    p[2 * i + 1] = (int16_t)std::lround(wave[i].imag() * k);
  }
  memset(p + 2 * wave.size(), 0, pad * 4);
  txLoPower(true);
  std::this_thread::sleep_for(std::chrono::milliseconds(2));   // LO relock
  ssize_t r = iio_buffer_push(b);
  // Push returns once the data is queued to the kernel (after the network upload when
  // remote); the DMA then plays it out in real time. Wait for it to drain.
  auto t0 = std::chrono::steady_clock::now();
  double secs = (double)n / cfg_.sample_rate;
  std::this_thread::sleep_until(t0 + std::chrono::microseconds((long long)(secs * 1e6) + 5000));
  iio_buffer_destroy(b);
  txLoPower(false);
  return r >= 0;
}

float SdrDevice::temperatureC() {
  iio_device* x = rx_ctx_ ? iio_context_find_device(rx_ctx_, "xadc") : nullptr;
  if (!x) return NAN;
  iio_channel* t = iio_device_find_channel(x, "temp0", false);
  double raw = 0, off = 0, scale = 0;
  if (!t || iio_channel_attr_read_double(t, "raw", &raw) || iio_channel_attr_read_double(t, "offset", &off) ||
      iio_channel_attr_read_double(t, "scale", &scale))
    return NAN;
  return (float)((raw + off) * scale / 1000.0);
}

}  // namespace sdr
