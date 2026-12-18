// mesh::Radio for a MeshCore app that shares the LibreSDR's radio through the modem service
// (meshcore-sdr-modem), using MeshCore's KISS modem protocol over TCP.
//
// It offers the same API as SDRRadio (the RadioLibWrapper-style calls MeshCore's examples use),
// so the apps build unmodified against either. The radio settings belong to the modem: calls
// that would change them (setParams, setTxPower) are noted and otherwise ignored, and the
// app's airtime estimates use the settings the modem reports.
#pragma once

#include <Mesh.h>
#include "dsp/lora_modem.h"
#include "radio/RadioTypes.h"

#include <atomic>
#include <cmath>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class KissRadio : public mesh::Radio {
public:
  // Same tap as SDRRadio: every good packet received (tx=false) and every packet sent (tx=true).
  std::function<void(bool tx, const uint8_t* raw, int len, float snr, float rssi, float score, uint32_t airtime_ms)>
      packet_tap;

  KissRadio();
  ~KissRadio();

  // host:port of the modem service. Returns at once; the connection is made (and remade) in the background.
  bool init(const std::string& host, int port, std::string& err);
  void shutdown();
  bool connected() const { return fd_.load() >= 0; }

  // ---- mesh::Radio
  void begin() override {}
  int recvRaw(uint8_t* bytes, int sz) override;
  uint32_t getEstAirtimeFor(int len_bytes) override;
  float packetScore(float snr, int packet_len) override;
  bool startSendRaw(const uint8_t* bytes, int len) override;
  bool isSendComplete() override;
  void onSendFinished() override {}
  void loop() override {}
  int getNoiseFloor() const override { return (int)noise_floor_dbm_.load(); }
  void triggerNoiseFloorCalibrate(int threshold) override { threshold_ = threshold; }
  void setCADEnabled(bool en) override { cad_ = en; }
  void resetAGC() override {}
  bool isInRecvMode() const override { return !tx_busy_.load(); }
  // Busy while the modem hears a packet or is sending (for any app), and while this app's own
  // packet is still on its way: MeshCore's listen-before-talk then waits, as with a LoRa chip.
  bool isReceiving() override { return channel_busy_.load() || tx_queued_.load(); }
  float getLastRSSI() const override { return last_rssi_; }
  float getLastSNR() const override { return last_snr_; }

  // ---- RadioLibWrapper-compatible API used by MeshCore examples
  void setParams(float freq_mhz, float bw_khz, uint8_t sf, uint8_t cr);
  void setTxPower(int8_t dbm);
  uint32_t getRngSeed();
  float getCurrentRSSI() { return current_rssi_.load(); }
  uint8_t getSpreadingFactor() const;
  uint32_t getPacketsRecv() const { return n_recv_; }
  uint32_t getPacketsRecvErrors() const { return 0; }   // CRC failures stay in the modem
  uint32_t getPacketsSent() const { return n_sent_; }
  void resetStats() { n_recv_ = n_sent_ = 0; }
  bool supportsRxBoostedGain() const { return false; }
  bool setRxBoostedGainMode(bool) { return false; }
  bool getRxBoostedGainMode() const { return false; }
  bool configSideDetectors(const uint8_t*, uint8_t, float) { return false; }
  void powerOff() { shutdown(); }

  // ---- status for the app's dashboard page
  RadioStatus status();
  std::vector<RxEvent> recentRx();      // packets this app received (good ones only)
  float temperatureC() const { return temp_c_.load(); }
  std::string uri() const { return host_ + ":" + std::to_string(port_); }

private:
  struct RxItem {
    std::vector<uint8_t> pkt;
    float snr = 0, rssi = 0;
    bool meta = false;
  };
  void ioThread();
  bool sendFrame(uint8_t type, const uint8_t* d, size_t n);
  bool sendHw(uint8_t sub, const uint8_t* d = nullptr, size_t n = 0);
  void onFrame(uint8_t type, const uint8_t* d, size_t n);
  void onConnected();
  void setModemParams(uint32_t freq_hz, uint32_t bw_hz, int sf, int cr);

  std::string host_;
  int port_ = 5020;
  std::thread io_;
  std::atomic<bool> running_{false};
  std::atomic<int> fd_{-1};
  std::mutex wr_mu_;

  std::mutex rx_mu_;
  std::deque<RxItem> rx_q_;
  bool rx_open_ = false;          // last queued packet may still get its RxMeta
  uint64_t rx_open_ms_ = 0;

  // Outgoing packets. MeshCore hands over one at a time but may give up waiting for one (its
  // send timeout) and hand over the next; nothing is ever refused, since MeshCore drops a packet
  // whose start fails. The modem takes one at a time from each app: the rest wait here.
  struct TxItem { uint32_t seq; std::vector<uint8_t> pkt; };
  std::mutex tx_mu_;
  std::deque<TxItem> tx_q_;       // front is with the modem when tx_inflight_
  bool tx_inflight_ = false;
  uint32_t tx_seq_ = 0;           // seq of MeshCore's current packet
  void pumpTx();                  // hand the next packet to the modem (tx_mu_ held)
  void onTxFinished(bool ok);
  std::atomic<bool> tx_busy_{false}, tx_done_{false};   // MeshCore's current packet: pending / done
  std::atomic<bool> tx_queued_{false};                  // any packet of ours not yet sent
  std::atomic<uint64_t> tx_deadline_{0};
  std::atomic<bool> channel_busy_{false};
  std::atomic<float> noise_floor_dbm_{-120}, current_rssi_{-120}, temp_c_{NAN};
  std::atomic<int> tx_dbm_{7};

  mutable std::mutex p_mu_;       // params_ / airtime model
  lora::Params params_;
  double freq_hz_ = 910.525e6;
  std::unique_ptr<lora::Modulator> airtime_;   // used only for frameSeconds()

  std::mutex ev_mu_;
  std::deque<RxEvent> events_;
  float last_rssi_ = 0, last_snr_ = 0;
  int threshold_ = 0;
  bool cad_ = false;
  uint32_t n_recv_ = 0, n_sent_ = 0;
  uint32_t tx_airtime_ms_ = 0;
};
