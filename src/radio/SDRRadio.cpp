#include "SDRRadio.h"
#include <Arduino.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <algorithm>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>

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
  if (c.kernel_buffers == 0) c.kernel_buffers = 32;   // ~0.5 s of slack before the DMA drops samples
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
  std::lock_guard<std::mutex> lm(mod_mu_);
  params_.preamble = params_.sf <= 8 ? 32 : 16;   // same as MeshCore's preambleLengthForSF()
  const auto& c = dev_.config();
  rx_.reset(new lora::Receiver(params_, c.sample_rate, c.if_offset,
                               [this](const lora::RxPacket& p) { onPacket(p); }));
  rx_->setCapture(capture_on_.load());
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
    if (p.crc_ok) packetWho(p.payload.data(), (int)p.payload.size(), e.who);
    e.overload = p.rssi_dbfs > -4.0f;   // a full-scale chirp is 0 dBFS: within 4 dB means the ADC clips
    if (e.overload) n_overloads_++;
    std::lock_guard<std::mutex> lk(ev_mu_);
    events_.push_back(e);
    while (events_.size() > 40) events_.pop_front();
  }
  if (!p.iq.empty()) saveCapture(p);
  if (!p.crc_ok) { n_recv_errors_++; return 0; }
  n_recv_++;
  last_snr_ = p.snr_db;
  last_rssi_ = toDbm(p.rssi_dbfs);
  int n = (int)std::min(p.payload.size(), (size_t)sz);
  memcpy(bytes, p.payload.data(), n);
  if (packet_tap) packet_tap(false, bytes, n, last_snr_, last_rssi_, packetScore(last_snr_, n), getEstAirtimeFor(n));
  return n;
}

// Writes NNN-ok|fail.cf32 (complex float, 4 samples per chip) and NNN.txt (packet facts and
// the AD9361 gain readings during it) to /tmp/mc_capture, keeping the newest 40 packets.
void SDRRadio::saveCapture(const lora::RxPacket& p) {
  unsigned n = capture_seq_++;
  char base[96];
  snprintf(base, sizeof base, "/tmp/mc_capture/%03u-%s", n % 1000, p.crc_ok ? "ok" : "fail");
  std::string f = std::string(base) + ".cf32";
  if (FILE* fp = fopen(f.c_str(), "wb")) { fwrite(p.iq.data(), sizeof(lora::cf), p.iq.size(), fp); fclose(fp); }
  f = std::string(base) + ".txt";
  if (FILE* fp = fopen(f.c_str(), "w")) {
    fprintf(fp, "ok=%d len=%zu snr=%.2f dbfs=%.2f cfo_hz=%.1f t_start=%.4f t_end=%.4f rate4=%.0f\n", p.crc_ok,
            p.payload.size(), p.snr_db, p.rssi_dbfs, p.cfo_hz, p.t_start, p.t_end, params_.bw * 4);
    std::lock_guard<std::mutex> g(gt_mu_);
    for (auto& e : gain_trace_)
      if (e.first > p.t_start - 0.3 && e.first < p.t_end + 0.1) fprintf(fp, "gain %.4f %.0f\n", e.first, e.second);
    fclose(fp);
  }
  if (n >= 40) {   // drop the capture from 40 packets ago
    unsigned old = n - 40;
    for (const char* k : {"ok", "fail"}) {
      snprintf(base, sizeof base, "/tmp/mc_capture/%03u-%s", old % 1000, k);
      unlink((std::string(base) + ".cf32").c_str());
      unlink((std::string(base) + ".txt").c_str());
    }
  }
}

uint32_t SDRRadio::getEstAirtimeFor(int len_bytes) {
  std::lock_guard<std::mutex> lk(mod_mu_);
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
  // Still finishing the last transmission (silence tail, buffer teardown): busy, so MeshCore's
  // listen-before-talk waits instead of having startSendRaw() refuse (which drops the packet).
  if (tx_busy_.load()) return true;
  {
    std::lock_guard<std::mutex> lk(modem_mu_);
    if (rx_ && rx_->busy()) return true;
  }
  if (threshold_ != 0 && getCurrentRSSI() > noise_floor_dbm_.load() + threshold_) return true;
  return false;
}

bool SDRRadio::startSendRaw(const uint8_t* bytes, int len) {
  if (tx_busy_.load()) return false;
  std::unique_ptr<lora::ModStream> st;
  {
    std::lock_guard<std::mutex> lk(mod_mu_);
    st.reset(new lora::ModStream(mod_->stream(bytes, len)));   // just the symbols: samples come as it streams
  }
  {
    std::lock_guard<std::mutex> lk(tx_mu_);
    tx_stream_ = std::move(st);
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
  // Real-time too (below RX): the DAC must be fed faster than it plays.
  {
    sched_param sp{};
    sp.sched_priority = 15;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0)
      fprintf(stderr, "SDRRadio: no real-time priority for TX (not root?)\n");
  }
  while (running_) {
    std::unique_ptr<lora::ModStream> st;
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
      st = std::move(tx_stream_);
      tx_pending_ = false;
    }
    if (!st) { tx_busy_ = false; tx_done_ = true; continue; }
    // blank the receiver for the whole transmission: FDD front end hears our own signal
    uint64_t dur = (uint64_t)(st->totalSamples() * 1000.0 / dev_.config().sample_rate);
    rx_guard_until_ms_ = nowMs() + dur + 400;
    auto t0 = nowMs();
    // Done for MeshCore when the frame has left (as a LoRa chip's TX-done): the tail of
    // transmit() is silence and teardown. tx_busy_ stays set until then, so no new frame starts
    // and the receiver stays blanked.
    bool signalled = false;
    bool ok = dev_.transmitStream([&](sdr::cf* d, size_t m) { return st->read(d, m); },
                                  [&] { signalled = true; tx_done_ = true; });
    tx_airtime_ms_ += (uint32_t)dur;
    rx_guard_until_ms_ = nowMs() + 30;
    if (!ok) fprintf(stderr, "SDRRadio: transmit failed\n");
    (void)t0;
    tx_busy_ = false;
    if (!signalled) tx_done_ = true;
  }
}

void SDRRadio::rxThread() {
  // The AD9361 DMA drops samples (an arbitrary amount) whenever every queued kernel buffer is
  // full, which shifts the symbol timing in the middle of a packet. Run this thread ahead of
  // ordinary processes so it is never that late.
  {
    sched_param sp{};
    sp.sched_priority = 20;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0)
      fprintf(stderr, "SDRRadio: no real-time priority for RX (not root?)\n");
  }
  std::vector<sdr::cf> blk;
  bool was_guarded = false;
  // Lost samples show up as wall-clock time running ahead of the samples received.
  uint64_t n_samples = 0, t_first = 0, t_prev = 0;
  double lag_prev_min = 1e9, lag_min = 1e9;
  int nblk = 0;
  while (running_) {
    if (!dev_.readBlock(blk)) {
      // Another program (e.g. Tezuka's iio_ws_proxy for the Radio page) can take the RX
      // stream from under us: after a few failed reads make a new buffer, once a second,
      // until it works again. The settings guard puts the AD9361 setup back.
      if (++rx_fail_ == 1 || rx_fail_ % 600 == 0) fprintf(stderr, "SDRRadio: RX read failed (%d)\n", rx_fail_);
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (rx_fail_ >= 5 && rx_fail_ % 10 == 5) {
        bool ok = dev_.reopenRx();
        if (ok) fprintf(stderr, "SDRRadio: RX buffer re-created after %d failed reads\n", rx_fail_);
      }
      t_first = 0;
      continue;
    }
    if (rx_fail_) { fprintf(stderr, "SDRRadio: RX back after %d failed reads\n", rx_fail_); rx_fail_ = 0; }
    {
      uint64_t now = nowMs();
      if (t_first == 0) { t_first = now; n_samples = 0; lag_prev_min = lag_min = 1e9; nblk = 0; }
      else if (now - t_prev > 100) fprintf(stderr, "SDRRadio: RX thread stalled %llu ms\n", (unsigned long long)(now - t_prev));
      t_prev = now;
      n_samples += blk.size();
      // wall time minus sample time: constant while nothing is lost (plus queueing delay)
      double lag = (now - t_first) / 1000.0 - (double)n_samples / dev_.config().sample_rate;
      if (lag < lag_min) lag_min = lag;
      if (++nblk >= 64) {                  // ~1 s: compare this second's minimum with the last
        if (lag_prev_min < 1e8 && lag_min > lag_prev_min + 0.02) {
          n_rx_gaps_++;
          rx_gap_ms_ += (uint32_t)((lag_min - lag_prev_min) * 1000);
          fprintf(stderr, "SDRRadio: RX samples lost (~%.0f ms)\n", (lag_min - lag_prev_min) * 1000);
        }
        lag_prev_min = lag_min;
        lag_min = 1e9;
        nblk = 0;
      }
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
    {
      static int chk = 0;
      if (++chk >= 64) {
        chk = 0;
        struct stat sb;
        bool on = stat("/tmp/mc_capture", &sb) == 0 && S_ISDIR(sb.st_mode);
        if (on != capture_on_.load()) { capture_on_ = on; rx_->setCapture(on); }
      }
      if (capture_on_.load()) {
        std::lock_guard<std::mutex> g(gt_mu_);
        gain_trace_.emplace_back((double)rx_->samplesIn() / dev_.config().sample_rate, cur_gain_db_.load());
        while (gain_trace_.size() > 400) gain_trace_.pop_front();
      }
    }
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
  s.n_rx_gaps = n_rx_gaps_.load();
  s.rx_gap_ms = rx_gap_ms_.load();
  s.n_recv = n_recv_; s.n_sent = n_sent_; s.n_recv_errors = n_recv_errors_;
  s.n_tx_airtime_ms = tx_airtime_ms_.load();
  s.transmitting = tx_busy_.load();
  s.hw_model = dev_.hwModel();
  s.uri = dev_.config().uri;
  return s;
}
