// Status types shared by SDRRadio (the AD9361 itself) and KissRadio (the shared modem service).
#pragma once
#include <cstdint>
#include <string>
#include "radio/PacketInfo.h"

// One reception attempt (good or failed CRC), for the dashboard's "recent receptions" list.
struct RxEvent {
  long time = 0;          // unix time
  bool ok = false;
  int len = 0;
  uint8_t header = 0;     // MeshCore packet header byte (good packets)
  float snr = 0, rssi_dbm = 0, rssi_dbfs = 0, gain_db = 0;
  bool overload = false;  // signal at the top of the ADC range: likely clipped
  PacketWho who;          // from / to / via / advert name (good packets)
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
