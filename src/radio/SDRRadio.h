// mesh::Radio implementation on top of the software LoRa modem + AD9361.
// Exposes the same public API MeshCore's examples expect from RadioLibWrapper
// (setParams, setTxPower, stats, ...) so simple_repeater builds unmodified.
#pragma once

#include <functional>
#include <Mesh.h>
#include "dsp/lora_modem.h"
#include "sdr/SdrDevice.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

// One reception attempt (good or failed CRC), for the dashboard's "recent receptions" list.
struct RxEvent {
  long time = 0;          // unix time
  bool ok = false;
  int len = 0;
  uint8_t header = 0;     // MeshCore packet header byte (good packets)
  float snr = 0, rssi_dbm = 0, rssi_dbfs = 0, gain_db = 0;
  bool overload = false;  // signal at the top of the ADC range: likely clipped
};

struct RadioStatus {
  double freq_mhz = 0, bw_khz = 0;
  int sf = 0, cr = 0, tx_power_dbm = 0;
  float noise_floor_dbm = 0, last_rssi = 0, last_snr = 0, temp_c = 0;
  double rx_gain_db = 0;   // gain in use now
  bool rx_agc = false;
  uint32_t n_overloads = 0;
  uint32_t n_rx_gaps = 0, rx_gap_ms = 0;
  uint32_t n_recv = 0, n_sent = 0, n_recv_errors = 0, n_tx_airtime_ms = 0;
  bool transmitting = false, receiving = false;
  std::string hw_model, uri;
};

class SDRRadio : public mesh::Radio {
public:
  // Called on the main loop thread for every good packet received (tx=false) and every packet
  // handed to the transmitter (tx=true). Used by the MQTT observer uplink.
  std::function<void(bool tx, const uint8_t* raw, int len, float snr, float rssi, float score, uint32_t airtime_ms)>
      packet_tap;

  SDRRadio();
  ~SDRRadio();

  // cfg.sample_rate / cfg.if_offset of 0 mean "automatic": chosen per LoRa bandwidth.
  bool init(const sdr::SdrConfig& cfg, std::string& err);
  void shutdown();

  // ---- mesh::Radio
  void begin() override {}
  int recvRaw(uint8_t* bytes, int sz) override;
  uint32_t getEstAirtimeFor(int len_bytes) override;
  float packetScore(float snr, int packet_len) override;
  bool startSendRaw(const uint8_t* bytes, int len) override;
  bool isSendComplete() override;
  void onSendFinished() override;
  void loop() override {}
  int getNoiseFloor() const override { return (int)noise_floor_dbm_.load(); }
  void triggerNoiseFloorCalibrate(int threshold) override { threshold_ = threshold; }
  void setCADEnabled(bool en) override { cad_ = en; }
  void resetAGC() override {}
  bool isInRecvMode() const override { return !tx_busy_.load(); }
  bool isReceiving() override;
  float getLastRSSI() const override { return last_rssi_; }
  float getLastSNR() const override { return last_snr_; }

  // ---- RadioLibWrapper-compatible API used by MeshCore examples
  void setParams(float freq_mhz, float bw_khz, uint8_t sf, uint8_t cr);
  void setTxPower(int8_t dbm);
  uint32_t getRngSeed();
  float getCurrentRSSI();
  uint8_t getSpreadingFactor() const { return (uint8_t)params_.sf; }
  uint32_t getPacketsRecv() const { return n_recv_; }
  uint32_t getPacketsRecvErrors() const { return n_recv_errors_; }
  uint32_t getPacketsSent() const { return n_sent_; }
  void resetStats() { n_recv_ = n_sent_ = n_recv_errors_ = 0; n_overloads_ = 0; }
  bool supportsRxBoostedGain() const { return false; }
  bool setRxBoostedGainMode(bool) { return false; }
  bool getRxBoostedGainMode() const { return false; }
  bool configSideDetectors(const uint8_t*, uint8_t, float) { return false; }
  void powerOff() { shutdown(); }

  // ---- extras for the web UI / status
  RadioStatus status();
  std::vector<RxEvent> recentRx();      // oldest first
  bool setRxGain(double db);
  // dBm = dBFS + rssi_offset - rx_gain (calibrate against a known node)
  void setRssiCalibration(float offset_db) { rssi_cal_ = offset_db; }
  sdr::SdrDevice& device() { return dev_; }

private:
  void rxThread();
  void txThread();
  void onPacket(const lora::RxPacket& p);
  float toDbm(float dbfs) const;
  void applyRatePlan();          // pick sample rate / IF for params_.bw
  double fixed_fs_ = 0, fixed_if_ = 0;   // user-forced values, 0 = automatic
  void rebuildModem();

  sdr::SdrDevice dev_;
  std::mutex modem_mu_;
  lora::Params params_;
  double freq_hz_ = 910.525e6;
  int tx_power_dbm_ = 10;
  std::unique_ptr<lora::Receiver> rx_;
  std::unique_ptr<lora::Modulator> mod_;
  std::mutex mod_mu_;            // guards mod_ only: building a waveform must never stall RX

  std::thread rx_thread_, tx_thread_;
  std::atomic<bool> running_{false};

  std::mutex q_mu_;
  std::deque<lora::RxPacket> rx_q_;

  std::mutex tx_mu_;
  std::condition_variable tx_cv_;
  std::vector<sdr::cf> tx_wave_;
  bool tx_pending_ = false;
  std::atomic<bool> tx_busy_{false}, tx_done_{false};
  std::atomic<uint64_t> rx_guard_until_ms_{0};
  std::atomic<uint32_t> tx_airtime_ms_{0};

  std::atomic<float> noise_floor_dbm_{-120};
  std::atomic<float> current_dbfs_{-100};
  std::atomic<float> cur_gain_db_{60};   // what the AD9361 is using (follows the AGC)
  // Diagnostics: while /tmp/mc_capture exists, every packet's samples and the gain readings
  // around it are written to /tmp/mc_capture/ (see saveCapture).
  std::atomic<bool> capture_on_{false};
  std::atomic<uint32_t> n_rx_gaps_{0}, rx_gap_ms_{0};   // DMA overruns: lost RX samples
  std::mutex gt_mu_;
  std::deque<std::pair<double, float>> gain_trace_;   // (seconds since RX start, gain dB)
  unsigned capture_seq_ = 0;
  void saveCapture(const lora::RxPacket& p);
  std::mutex ev_mu_;
  std::deque<RxEvent> events_;
  std::atomic<uint32_t> n_overloads_{0};
  float last_rssi_ = 0, last_snr_ = 0;
  float rssi_cal_ = -10.0f;   // rough default; see setRssiCalibration
  int threshold_ = 0;
  bool cad_ = false;
  uint32_t n_recv_ = 0, n_sent_ = 0, n_recv_errors_ = 0;
};
