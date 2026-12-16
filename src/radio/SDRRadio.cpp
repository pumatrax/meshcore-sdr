#include "SDRRadio.h"
#include <Arduino.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <algorithm>
#include <ctime>

static uint64_t nowMs() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}

SDRRadio::SDRRadio() {
  params_.sf = 7; params_.cr = 1; params_.bw = 62500; params_.preamble = 32; params_.sync = 0x12;
}

SDRRadio::~SDRRadio() { shutdown(); }

// The receiver decimates by an integer to 4 samples/chip, so the sample rate must be an
// exact multiple of 4 x BW. Use the smallest such rate >= 1 MSPS (exactly 1 MSPS for every
// LoRa bandwidth up to 250 kHz, 2 MSPS for 500 kHz) and put the channel at fs/4, centred
// in the positive half-band, away from DC and the LO leakage.
void SDRRadio::applyRatePlan() {
  double chip4 = 4 * params_.bw;
  double fs = fixed_fs_;
  if (fs <= 0) {
    int d = (int)std::ceil(1e6 / chip4 - 1e-9);
    fs = chip4 * (d < 1 ? 1 : d);
  } else if (std::fabs(fs / chip4 - std::round(fs / chip4)) > 1e-6) {
    fprintf(stderr, "SDRRadio: warning: %.0f S/s is not a multiple of 4 x BW (%.1f Hz): timing will drift\n", fs, params_.bw);
  }
  double ifo = fixed_if_ > 0 ? fixed_if_ : fs / 4;
  if (ifo - params_.bw / 2 < 20e3 || ifo + params_.bw / 2 > 0.45 * fs)
    fprintf(stderr, "SDRRadio: warning: IF %.0f Hz does not fit BW %.1f kHz at %.0f S/s\n", ifo, params_.bw / 1e3, fs);
  double rfbw = std::max(500e3, 0.8 * fs);
  const auto& c = dev_.config();
  if (c.sample_rate != fs || c.if_offset != ifo || c.rf_bandwidth != rfbw) {
    dev_.setSampleRate(fs, ifo, rfbw);
    fprintf(stderr, "SDRRadio: BW %.3f kHz -> %.3f MSPS, IF %.1f kHz\n", params_.bw / 1e3, fs / 1e6, ifo / 1e3);
  }
}

bool SDRRadio::init(const sdr::SdrConfig& cfg, std::string& err) {
  fixed_fs_ = cfg.sample_rate;
  fixed_if_ = cfg.if_offset;
  sdr::SdrConfig c = cfg;
  if (c.sample_rate <= 0) c.sample_rate = 1e6;
  if (c.if_offset <= 0) c.if_offset = c.sample_rate / 4;
  if (!dev_.open(c, err)) return false;
  cur_gain_db_ = (float)dev_.readRxGain();
  applyRatePlan();
  dev_.setFrequency(freq_hz_);
  setTxPower((int8_t)tx_power_dbm_);
  rebuildModem();
  running_ = true;
  rx_thread_ = std::thread(&SDRRadio::rxThread, this);
  tx_thread_ = std::thread(&SDRRadio::txThread, this);
  return true;
}

void SDRRadio::shutdown() {
  if (!running_.exchange(false)) return;
  tx_cv_.notify_all();
  if (tx_thread_.joinable()) tx_thread_.join();
  if (rx_thread_.joinable()) rx_thread_.join();
  dev_.close();
}

void SDRRadio::rebuildModem() {
  std::lock_guard<std::mutex> lk(modem_mu_);
  params_.preamble = params_.sf <= 8 ? 32 : 16;   // same as MeshCore's preambleLengthForSF()
  const auto& c = dev_.config();
  rx_.reset(new lora::Receiver(params_, c.sample_rate, c.if_offset,
                               [this](const lora::RxPacket& p) { onPacket(p); }));
  mod_.reset(new lora::Modulator(params_, c.sample_rate, c.if_offset));
}

void SDRRadio::setParams(float freq_mhz, float bw_khz, uint8_t sf, uint8_t cr) {
  freq_hz_ = (double)freq_mhz * 1e6;
  params_.bw = lora::snapBandwidth((double)bw_khz * 1e3);
  params_.sf = sf;
  params_.cr = cr >= 5 ? cr - 4 : cr;    // MeshCore passes the denominator (5..8)
  applyRatePlan();
  dev_.setFrequency(freq_hz_);
  rebuildModem();
}

void SDRRadio::setTxPower(int8_t dbm) {
  // AD9361 delivers roughly +7 dBm at 0 dB attenuation around 900 MHz (no external PA on LibreSDR).
  tx_power_dbm_ = dbm;
  const double max_out = 7.0;
  dev_.setTxAttenuation(max_out - dbm);
}

bool SDRRadio::setRxGain(double db) {
  bool ok = dev_.setRxGain(db);
  cur_gain_db_ = (float)dev_.readRxGain();
  return ok;
}

uint32_t SDRRadio::getRngSeed() {
  uint32_t s = 0;
  FILE* f = fopen("/dev/urandom", "rb");
  if (f) { if (fread(&s, 4, 1, f) != 1) s = (uint32_t)nowMs(); fclose(f); }
  return s;
}

float SDRRadio::toDbm(float dbfs) const {
  return dbfs + rssi_cal_ - cur_gain_db_.load();
}

float SDRRadio::getCurrentRSSI() { return toDbm(current_dbfs_.load()); }

void SDRRadio::onPacket(const lora::RxPacket& p) {
  std::lock_guard<std::mutex> lk(q_mu_);
  if (rx_q_.size() < 16) rx_q_.push_back(p);
}

int SDRRadio::recvRaw(uint8_t* bytes, int sz) {
  lora::RxPacket p;
  {
    std::lock_guard<std::mutex> lk(q_mu_);
    if (rx_q_.empty()) return 0;
    p = std::move(rx_q_.front());
    rx_q_.pop_front();
  }
  {
    RxEvent e;
    e.time = (long)time(nullptr);
    e.ok = p.crc_ok;
    e.len = (int)p.payload.size();
    e.header = p.crc_ok && !p.payload.empty() ? p.payload[0] : 0;
    e.snr = p.snr_db;
    e.rssi_dbfs = p.rssi_dbfs;
    e.rssi_dbm = toDbm(p.rssi_dbfs);
    e.gain_db = cur_gain_db_.load();
    e.overload = p.rssi_dbfs > -4.0f;   // a full-scale chirp is 0 dBFS: within 4 dB means the ADC clips
    if (e.overload) n_overloads_++;
    std::lock_guard<std::mutex> lk(ev_mu_);
    events_.push_back(e);
    while (events_.size() > 40) events_.pop_front();
  }
  if (!p.crc_ok) { n_recv_errors_++; return 0; }
  n_recv_++;
  last_snr_ = p.snr_db;
  last_rssi_ = toDbm(p.rssi_dbfs);
  int n = (int)std::min(p.payload.size(), (size_t)sz);
  memcpy(bytes, p.payload.data(), n);
  if (packet_tap) packet_tap(false, bytes, n, last_snr_, last_rssi_, packetScore(last_snr_, n), getEstAirtimeFor(n));
  return n;
}

uint32_t SDRRadio::getEstAirtimeFor(int len_bytes) {
  std::lock_guard<std::mutex> lk(modem_mu_);
  return (uint32_t)std::ceil(mod_->frameSeconds(len_bytes) * 1000.0);
}

// Same as MeshCore's RadioLibWrapper::packetScore(), which scores every packet as if it
// were SF10 ("assume sf=10"), so this repeater times its flood relays like the others.
float SDRRadio::packetScore(float snr, int packet_len) {
  static const float thr[] = {-7.5f, -10.f, -12.5f, -15.f, -17.5f, -20.f};
  const int sf = 10;
  if (snr < thr[sf - 7]) return 0;
  float s = (snr - thr[sf - 7]) / 10.0f * (1 - packet_len / 256.0f);
  return std::max(0.0f, std::min(1.0f, s));
}

bool SDRRadio::isReceiving() {
  {
    std::lock_guard<std::mutex> lk(modem_mu_);
    if (rx_ && rx_->busy()) return true;
  }
  if (threshold_ != 0 && getCurrentRSSI() > noise_floor_dbm_.load() + threshold_) return true;
  return false;
}

bool SDRRadio::startSendRaw(const uint8_t* bytes, int len) {
  if (tx_busy_.load()) return false;
  std::vector<sdr::cf> w;
  {
    std::lock_guard<std::mutex> lk(modem_mu_);
    w = mod_->modulate(bytes, len);
  }
  {
    std::lock_guard<std::mutex> lk(tx_mu_);
    tx_wave_ = std::move(w);
    tx_pending_ = true;
    tx_done_ = false;
    tx_busy_ = true;
  }
  tx_cv_.notify_one();
  if (packet_tap) packet_tap(true, bytes, len, 0, 0, 0, getEstAirtimeFor(len));
  return true;
}

bool SDRRadio::isSendComplete() {
  if (tx_done_.load()) {
    tx_done_ = false;
    n_sent_++;
    return true;
  }
  return false;
}

void SDRRadio::onSendFinished() {}

void SDRRadio::txThread() {
  while (running_) {
    std::vector<sdr::cf> w;
    {
      std::unique_lock<std::mutex> lk(tx_mu_);
      // While idle, check every few seconds that nothing else retuned the AD9361
      // (on Tezuka the dashboard and other services can write the same attributes).
      if (!tx_cv_.wait_for(lk, std::chrono::seconds(3), [this] { return tx_pending_ || !running_; })) {
        lk.unlock();
        std::string fixed = dev_.enforceSettings();
        if (!fixed.empty()) fprintf(stderr, "SDRRadio: AD9361 settings changed externally, restored:%s\n", fixed.c_str());
        continue;
      }
      if (!running_) break;
      w = std::move(tx_wave_);
      tx_pending_ = false;
    }
    // blank the receiver for the whole transmission: FDD front end hears our own signal
    uint64_t dur = (uint64_t)(w.size() * 1000.0 / dev_.config().sample_rate);
    rx_guard_until_ms_ = nowMs() + dur + 400;
    auto t0 = nowMs();
    bool ok = dev_.transmit(w);
    tx_airtime_ms_ += (uint32_t)dur;
    rx_guard_until_ms_ = nowMs() + 30;
    if (!ok) fprintf(stderr, "SDRRadio: transmit failed\n");
    (void)t0;
    tx_busy_ = false;
    tx_done_ = true;
  }
}

void SDRRadio::rxThread() {
  std::vector<sdr::cf> blk;
  bool was_guarded = false;
  while (running_) {
    if (!dev_.readBlock(blk)) {
      fprintf(stderr, "SDRRadio: RX read failed\n");
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    bool guarded = tx_busy_.load() || nowMs() < rx_guard_until_ms_.load();
    std::lock_guard<std::mutex> lk(modem_mu_);
    if (guarded) {
      if (!was_guarded) rx_->reset();
      was_guarded = true;
      continue;
    }
    if (was_guarded) { rx_->reset(); was_guarded = false; }
    // With AGC the gain moves on its own: track it (a sysfs read, ~60 per second) so RSSI stays in dBm.
    if (dev_.rxAgc()) cur_gain_db_ = (float)dev_.readRxGain();
    rx_->process(blk.data(), blk.size());
    // in-channel power estimate for RSSI / LBT uses the receiver's noise tracker
    float nf = rx_->noiseFloorDbfs();
    current_dbfs_ = nf;
    noise_floor_dbm_ = toDbm(nf);
  }
}

std::vector<RxEvent> SDRRadio::recentRx() {
  std::lock_guard<std::mutex> lk(ev_mu_);
  return std::vector<RxEvent>(events_.begin(), events_.end());
}

RadioStatus SDRRadio::status() {
  RadioStatus s;
  s.freq_mhz = freq_hz_ / 1e6;
  s.bw_khz = params_.bw / 1e3;
  s.sf = params_.sf;
  s.cr = params_.cr + 4;
  s.tx_power_dbm = tx_power_dbm_;
  s.noise_floor_dbm = noise_floor_dbm_.load();
  s.last_rssi = last_rssi_;
  s.last_snr = last_snr_;
  s.temp_c = dev_.temperatureC();
  s.rx_gain_db = cur_gain_db_.load();
  s.rx_agc = dev_.rxAgc();
  s.n_overloads = n_overloads_.load();
  s.n_recv = n_recv_; s.n_sent = n_sent_; s.n_recv_errors = n_recv_errors_;
  s.n_tx_airtime_ms = tx_airtime_ms_.load();
  s.transmitting = tx_busy_.load();
  s.hw_model = dev_.hwModel();
  s.uri = dev_.config().uri;
  return s;
}
