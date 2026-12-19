#include "target.h"
#include <cstdio>
#include <unistd.h>
#include <string>

LinuxBoard board;
RadioDriver radio_driver;
LinuxRTCClock rtc_clock;
SensorManager sensors;

// Sample rate and IF offset 0 = automatic (chosen per LoRa bandwidth by SDRRadio).
sdr::SdrConfig g_sdr_config = [] {
  sdr::SdrConfig c;
  c.sample_rate = 0;
  c.if_offset = 0;
  return c;
}();
float g_rssi_calibration = -10.0f;

class UrandomRNG : public mesh::RNG {
public:
  void random(uint8_t* dest, size_t sz) override {
    FILE* f = fopen("/dev/urandom", "rb");
    size_t got = f ? fread(dest, 1, sz, f) : 0;
    if (f) fclose(f);
    for (size_t i = got; i < sz; i++) dest[i] = (uint8_t)::random(0, 256);
  }
};

#ifdef MESHCORE_SDR_KISS
std::string g_kiss_host = "127.0.0.1";
int g_kiss_port = 5020;

bool radio_init() {
  std::string err;
  radio_driver.init(g_kiss_host, g_kiss_port, err);   // connects (and reconnects) in the background
  board.temperature_fn = [] { return radio_driver.temperatureC(); };
  fprintf(stderr, "radio: shared modem service at %s:%d\n", g_kiss_host.c_str(), g_kiss_port);
  return true;
}
#else
bool radio_init() {
  std::string err;
  if (!radio_driver.init(g_sdr_config, err)) {
    fprintf(stderr, "SDR init failed: %s\n", err.c_str());
    // MeshCore's setup() answers a failed radio_init() with halt(), an endless busy loop: on
    // Linux that burns a core, ignores SIGTERM and never retries. Exit instead; the init
    // script's loop restarts us in 2 s (e.g. once another program frees the RX buffer).
    fflush(stderr);
    _exit(3);
  }
  radio_driver.setRssiCalibration(g_rssi_calibration);
  board.temperature_fn = [] { return radio_driver.device().temperatureC(); };
  const auto& c = radio_driver.device().config();
  fprintf(stderr, "SDR: %s via %s, %.3f MSPS, IF offset %.1f kHz\n", radio_driver.device().hwModel().c_str(),
          g_sdr_config.uri.c_str(), c.sample_rate / 1e6, c.if_offset / 1e3);
  return true;
}
#endif

mesh::LocalIdentity radio_new_identity() {
  UrandomRNG rng;
  return mesh::LocalIdentity(&rng);
}

// ---- LinuxRTCClock persistence
void LinuxRTCClock::load() {
  if (state_file_.empty()) return;
  FILE* f = fopen(state_file_.c_str(), "r");
  if (!f) return;
  long long saved = 0;
  if (fscanf(f, "%lld", &saved) == 1) {
    long long now = (long long)time(nullptr);
    // System clock looks unset (no RTC/NTP): resume from the last known time instead.
    if (now < kValidEpoch && saved > now) { offset_ = saved - now; bridging_ = true; }
  }
  fclose(f);
}

void LinuxRTCClock::save(uint32_t t) {
  if (state_file_.empty()) return;
  FILE* f = fopen(state_file_.c_str(), "w");
  if (!f) return;
  fprintf(f, "%u\n", t);
  fclose(f);
}
