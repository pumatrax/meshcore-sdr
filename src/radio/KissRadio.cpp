#include "KissRadio.h"
#include "modem/Kiss.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

static uint64_t nowMs() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}

KissRadio::KissRadio() {
  params_.sf = 7; params_.cr = 1; params_.bw = 62500; params_.preamble = 32; params_.sync = 0x12;
  airtime_.reset(new lora::Modulator(params_, 1e6, 250e3));
}

KissRadio::~KissRadio() { shutdown(); }

bool KissRadio::init(const std::string& host, int port, std::string& err) {
  host_ = host;
  port_ = port;
  (void)err;
  running_ = true;
  io_ = std::thread(&KissRadio::ioThread, this);
  return true;
}

void KissRadio::shutdown() {
  if (!running_.exchange(false)) return;
  int fd = fd_.exchange(-1);
  if (fd >= 0) ::shutdown(fd, SHUT_RDWR), close(fd);
  if (io_.joinable()) io_.join();
}

// ------------------------------------------------------------------ settings
void KissRadio::setModemParams(uint32_t freq_hz, uint32_t bw_hz, int sf, int cr) {
  std::lock_guard<std::mutex> lk(p_mu_);
  lora::Params p = params_;
  p.bw = lora::snapBandwidth((double)bw_hz);
  p.sf = sf;
  p.cr = cr >= 5 ? cr - 4 : cr;
  p.preamble = p.sf <= 8 ? 32 : 16;   // as MeshCore's preambleLengthForSF()
  bool changed = p.bw != params_.bw || p.sf != params_.sf || p.cr != params_.cr;
  freq_hz_ = freq_hz;
  params_ = p;
  if (changed || !airtime_) airtime_.reset(new lora::Modulator(params_, 1e6, 250e3));
}

void KissRadio::setParams(float freq_mhz, float bw_khz, uint8_t sf, uint8_t cr) {
  // The radio is shared and its settings are the modem's. Note a difference so it shows in the log.
  std::lock_guard<std::mutex> lk(p_mu_);
  int crd = params_.cr + 4;
  if (std::fabs(freq_mhz * 1e6 - freq_hz_) > 500 || std::fabs(bw_khz * 1e3 - params_.bw) > 100 || sf != params_.sf ||
      (cr >= 5 ? cr : cr + 4) != crd)
    fprintf(stderr, "KissRadio: app asks for %.4f MHz BW %.1f SF%d CR%d; the modem's settings apply (%.4f MHz BW %.1f SF%d CR%d)\n",
            freq_mhz, bw_khz, sf, cr, freq_hz_ / 1e6, params_.bw / 1e3, params_.sf, crd);
}

void KissRadio::setTxPower(int8_t dbm) {
  if (dbm != tx_dbm_.load())
    fprintf(stderr, "KissRadio: app asks for %d dBm; the modem's TX power applies (%d dBm)\n", dbm, tx_dbm_.load());
}

uint8_t KissRadio::getSpreadingFactor() const {
  std::lock_guard<std::mutex> lk(p_mu_);
  return (uint8_t)params_.sf;
}

uint32_t KissRadio::getRngSeed() {
  uint32_t s = 0;
  FILE* f = fopen("/dev/urandom", "rb");
  if (f) { if (fread(&s, 4, 1, f) != 1) s = (uint32_t)nowMs(); fclose(f); }
  return s;
}

uint32_t KissRadio::getEstAirtimeFor(int len_bytes) {
  std::lock_guard<std::mutex> lk(p_mu_);
  return (uint32_t)std::ceil(airtime_->frameSeconds(len_bytes) * 1000.0);
}

// Same as SDRRadio / MeshCore's RadioLibWrapper::packetScore() ("assume sf=10").
float KissRadio::packetScore(float snr, int packet_len) {
  static const float thr[] = {-7.5f, -10.f, -12.5f, -15.f, -17.5f, -20.f};
  const int sf = 10;
  if (snr < thr[sf - 7]) return 0;
  float s = (snr - thr[sf - 7]) / 10.0f * (1 - packet_len / 256.0f);
  return std::max(0.0f, std::min(1.0f, s));
}

// ------------------------------------------------------------------ data path
int KissRadio::recvRaw(uint8_t* bytes, int sz) {
  RxItem it;
  {
    std::lock_guard<std::mutex> lk(rx_mu_);
    if (rx_q_.empty()) return 0;
    // The newest packet waits for its RxMeta, which the modem sends right behind it.
    if (rx_q_.size() == 1 && rx_open_ && nowMs() - rx_open_ms_ < 100) return 0;
    it = std::move(rx_q_.front());
    rx_q_.pop_front();
  }
  n_recv_++;
  last_snr_ = it.snr;
  last_rssi_ = it.rssi;
  int n = (int)std::min(it.pkt.size(), (size_t)sz);
  memcpy(bytes, it.pkt.data(), n);
  {
    RxEvent e;
    e.time = (long)time(nullptr);
    e.ok = true;
    e.len = n;
    e.header = n > 0 ? bytes[0] : 0;
    e.snr = it.snr;
    e.rssi_dbm = it.rssi;
    packetWho(bytes, n, e.who);
    std::lock_guard<std::mutex> lk(ev_mu_);
    events_.push_back(e);
    while (events_.size() > 40) events_.pop_front();
  }
  if (packet_tap) packet_tap(false, bytes, n, last_snr_, last_rssi_, packetScore(last_snr_, n), getEstAirtimeFor(n));
  return n;
}

bool KissRadio::startSendRaw(const uint8_t* bytes, int len) {
  if (fd_.load() < 0 || len < 1 || len > (int)kiss::MAX_PACKET) return false;
  uint32_t air = getEstAirtimeFor(len);
  {
    std::lock_guard<std::mutex> lk(tx_mu_);
    if (tx_q_.size() >= 8) {   // the modem is not taking packets at all
      fprintf(stderr, "KissRadio: modem not sending, packet dropped\n");
      return false;
    }
    tx_q_.push_back({++tx_seq_, std::vector<uint8_t>(bytes, bytes + len)});
    tx_queued_ = true;
    tx_busy_ = true;
    tx_done_ = false;
    // a packet's TX done can be held up by the channel and other apps' packets: allow for that
    tx_deadline_ = nowMs() + air * 4 + 5000;
    pumpTx();
  }
  tx_airtime_ms_ += air;
  if (packet_tap) packet_tap(true, bytes, len, 0, 0, 0, air);
  return true;
}

void KissRadio::pumpTx() {
  if (tx_inflight_ || tx_q_.empty()) return;
  if (sendFrame(kiss::CMD_DATA, tx_q_.front().pkt.data(), tx_q_.front().pkt.size())) tx_inflight_ = true;
}

bool KissRadio::isSendComplete() {
  if (tx_done_.exchange(false)) {
    n_sent_++;
    return true;
  }
  if (tx_busy_.load() && nowMs() > tx_deadline_.load()) {   // no TxDone: stop waiting (it may still go out)
    fprintf(stderr, "KissRadio: no TX done from the modem in time\n");
    tx_busy_ = false;   // MeshCore moves on; anything still queued keeps isReceiving() busy
    return true;
  }
  return false;
}

// TxDone (or a refusal) for the packet the modem had: retire it, report it if it is the one
// MeshCore is waiting for, and pass on the next.
void KissRadio::onTxFinished(bool ok) {
  std::lock_guard<std::mutex> lk(tx_mu_);
  if (!tx_inflight_ || tx_q_.empty()) return;
  uint32_t seq = tx_q_.front().seq;
  tx_q_.pop_front();
  tx_queued_ = !tx_q_.empty();
  tx_inflight_ = false;
  if (!ok) fprintf(stderr, "KissRadio: modem reports TX failed\n");
  if (seq == tx_seq_) {
    tx_busy_ = false;
    tx_done_ = true;
  }
  pumpTx();
}

// ------------------------------------------------------------------ connection
bool KissRadio::sendFrame(uint8_t type, const uint8_t* d, size_t n) {
  std::string out;
  kiss::encode(type, d, n, out);
  std::lock_guard<std::mutex> lk(wr_mu_);
  int fd = fd_.load();
  if (fd < 0) return false;
  size_t off = 0;
  while (off < out.size()) {
    ssize_t w = send(fd, out.data() + off, out.size() - off, MSG_NOSIGNAL);
    if (w <= 0) return false;
    off += (size_t)w;
  }
  return true;
}

bool KissRadio::sendHw(uint8_t sub, const uint8_t* d, size_t n) {
  std::vector<uint8_t> b(1 + n);
  b[0] = sub;
  if (n) memcpy(b.data() + 1, d, n);
  return sendFrame(kiss::CMD_SETHARDWARE, b.data(), b.size());
}

void KissRadio::onConnected() {
  // The app's MeshCore code does its own listen-before-talk and delays, as on a LoRa chip:
  // ask the modem to send as soon as the channel is clear.
  uint8_t v = 0;
  sendFrame(kiss::CMD_TXDELAY, &v, 1);
  v = 255;
  sendFrame(kiss::CMD_PERSISTENCE, &v, 1);
  v = 1;
  sendFrame(kiss::CMD_SLOTTIME, &v, 1);
  v = 1;
  sendHw(kiss::HW_SET_SIGNAL_REPORT, &v, 1);
  sendHw(kiss::HW_GET_RADIO);
  sendHw(kiss::HW_GET_TX_POWER);
  sendHw(kiss::HW_GET_NOISE_FLOOR);
  sendHw(kiss::HW_GET_MCU_TEMP);
}

void KissRadio::onFrame(uint8_t type, const uint8_t* d, size_t n) {
  if ((type >> 4) != 0) return;
  if ((type & 0x0F) == kiss::CMD_DATA) {
    if (n < 1 || n > kiss::MAX_PACKET) return;
    std::lock_guard<std::mutex> lk(rx_mu_);
    RxItem it;
    it.pkt.assign(d, d + n);
    it.snr = 0;
    it.rssi = noise_floor_dbm_.load();
    rx_q_.push_back(std::move(it));
    while (rx_q_.size() > 32) rx_q_.pop_front();
    rx_open_ = true;
    rx_open_ms_ = nowMs();
    return;
  }
  if ((type & 0x0F) != kiss::CMD_SETHARDWARE || n < 1) return;
  uint8_t sub = d[0];
  const uint8_t* a = d + 1;
  size_t an = n - 1;
  switch (sub) {
    case kiss::HW_RESP_RX_META: {
      std::lock_guard<std::mutex> lk(rx_mu_);
      if (an >= 2 && rx_open_ && !rx_q_.empty()) {
        rx_q_.back().snr = (int8_t)a[0] / 4.0f;
        rx_q_.back().rssi = (int8_t)a[1];
        rx_q_.back().meta = true;
      }
      rx_open_ = false;
      break;
    }
    case kiss::HW_RESP_TX_DONE:
      onTxFinished(an >= 1 && a[0] != 0);
      break;
    case kiss::HW_RESP_ERROR:
      // TxBusy: the modem would not take the packet (should not happen: one at a time).
      if (an >= 1 && a[0] == kiss::ERR_TX_BUSY) {
        fprintf(stderr, "KissRadio: modem refused a packet (busy)\n");
        onTxFinished(false);
      }
      break;
    case kiss::hwResp(kiss::HW_GET_RADIO):
      if (an >= 10) setModemParams(kiss::getLe32(a), kiss::getLe32(a + 4), a[8], a[9]);
      break;
    case kiss::hwResp(kiss::HW_GET_TX_POWER):
      if (an >= 1) tx_dbm_ = (int8_t)a[0];
      break;
    case kiss::hwResp(kiss::HW_IS_CHANNEL_BUSY):
      if (an >= 1) channel_busy_ = a[0] != 0;
      break;
    case kiss::hwResp(kiss::HW_GET_NOISE_FLOOR):
      if (an >= 2) noise_floor_dbm_ = (float)(int16_t)(a[0] | a[1] << 8);
      break;
    case kiss::hwResp(kiss::HW_GET_CURRENT_RSSI):
      if (an >= 1) current_rssi_ = (float)(int8_t)a[0];
      break;
    case kiss::hwResp(kiss::HW_GET_MCU_TEMP):
      if (an >= 2) temp_c_ = (int16_t)(a[0] | a[1] << 8) / 10.0f;
      break;
  }
}

void KissRadio::ioThread() {
  uint64_t next_busy = 0, next_slow = 0;
  kiss::Decoder dec;
  while (running_) {
    if (fd_.load() < 0) {
      addrinfo hints{}, *res = nullptr;
      hints.ai_family = AF_INET;
      hints.ai_socktype = SOCK_STREAM;
      int fd = -1;
      if (getaddrinfo(host_.c_str(), std::to_string(port_).c_str(), &hints, &res) == 0 && res) {
        fd = socket(res->ai_family, res->ai_socktype, 0);
        if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) != 0) { close(fd); fd = -1; }
        freeaddrinfo(res);
      }
      if (fd < 0) {
        static uint64_t last_note = 0;
        if (nowMs() - last_note > 30000) {
          fprintf(stderr, "KissRadio: waiting for the modem service at %s:%d\n", host_.c_str(), port_);
          last_note = nowMs();
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
        continue;
      }
      int one = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      dec = kiss::Decoder();
      fd_ = fd;
      fprintf(stderr, "KissRadio: connected to the modem service at %s:%d\n", host_.c_str(), port_);
      onConnected();
      {
        std::lock_guard<std::mutex> lk(tx_mu_);
        pumpTx();
      }
    }
    int fd = fd_.load();
    if (fd < 0) continue;
    uint64_t now = nowMs();
    // Channel state for MeshCore's listen-before-talk, kept fresh in the background.
    if (now >= next_busy) { sendHw(kiss::HW_IS_CHANNEL_BUSY); next_busy = now + 20; }
    if (now >= next_slow) {
      sendHw(kiss::HW_GET_NOISE_FLOOR);
      sendHw(kiss::HW_GET_CURRENT_RSSI);
      sendHw(kiss::HW_GET_RADIO);
      sendHw(kiss::HW_GET_TX_POWER);
      sendHw(kiss::HW_GET_MCU_TEMP);
      next_slow = now + 2000;
    }
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, 10) <= 0) continue;
    uint8_t buf[2048];
    ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n <= 0) {
      fprintf(stderr, "KissRadio: lost the modem service, reconnecting\n");
      {
        std::lock_guard<std::mutex> lk(wr_mu_);
        if (fd_.exchange(-1) >= 0) close(fd);
      }
      channel_busy_ = false;
      {
        // whatever the modem had is lost with the connection; the rest is sent after reconnecting
        std::lock_guard<std::mutex> lk(tx_mu_);
        if (tx_inflight_ && !tx_q_.empty()) {
          if (tx_q_.front().seq == tx_seq_) { tx_busy_ = false; tx_done_ = true; }
          tx_q_.pop_front();
        }
        tx_queued_ = !tx_q_.empty();
        tx_inflight_ = false;
      }
      continue;
    }
    dec.feed(buf, (size_t)n, [this](uint8_t t, const uint8_t* d, size_t len) { onFrame(t, d, len); });
  }
}

// ------------------------------------------------------------------ status
std::vector<RxEvent> KissRadio::recentRx() {
  std::lock_guard<std::mutex> lk(ev_mu_);
  return std::vector<RxEvent>(events_.begin(), events_.end());
}

RadioStatus KissRadio::status() {
  RadioStatus s;
  {
    std::lock_guard<std::mutex> lk(p_mu_);
    s.freq_mhz = freq_hz_ / 1e6;
    s.bw_khz = params_.bw / 1e3;
    s.sf = params_.sf;
    s.cr = params_.cr + 4;
  }
  s.tx_power_dbm = tx_dbm_.load();
  s.noise_floor_dbm = noise_floor_dbm_.load();
  s.last_rssi = last_rssi_;
  s.last_snr = last_snr_;
  s.temp_c = temp_c_.load();
  s.n_recv = n_recv_;
  s.n_sent = n_sent_;
  s.n_tx_airtime_ms = tx_airtime_ms_;
  s.transmitting = tx_busy_.load();
  s.hw_model = connected() ? "LibreSDR modem service" : "modem service not connected";
  s.uri = "kiss://" + uri();
  return s;
}
