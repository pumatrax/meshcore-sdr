// MainBoard + RTC for a Linux host (the LibreSDR's Zynq ARM, or a PC driving it over IP).
#pragma once
#include <MeshCore.h>
#include <helpers/KeyValueStore.h>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <string>

class LinuxBoard : public mesh::MainBoard {
public:
  std::function<float()> temperature_fn;
  int exit_code_on_reboot = 42;

  void begin() {}
  void loop() {}
  // The LibreSDR runs from USB/DC and has no sensor on its supply input, so report a fixed
  // value. MeshCore apps scale millivolts as a 1-cell Li-ion (4200 = 100%); 0 = unknown.
  uint16_t batt_milli_volts = 4200;
  uint16_t getBattMilliVolts() override { return batt_milli_volts; }
  float getMCUTemperature() override { return temperature_fn ? temperature_fn() : NAN; }
  const char* getManufacturerName() const override { return "LibreSDR (Zynq+AD9361)"; }
  void reboot() override { exit(exit_code_on_reboot); }   // the service manager restarts us
  uint8_t getStartupReason() const override { return 0; }  // BD_STARTUP_NORMAL
  bool isExternalPowered() override { return true; }
  void attachDynamicPrefs(KeyValueStore*) {}
};

// Wall clock = system time + an offset set by "clock sync" / "time <epoch>".
// The offset is persisted so a board without RTC/NTP keeps sane time across restarts.
class LinuxRTCClock : public mesh::RTCClock {
public:
  void setStateFile(const std::string& path) { state_file_ = path; load(); }
  uint32_t getCurrentTime() override { return (uint32_t)((int64_t)time(nullptr) + offset_); }
  void setCurrentTime(uint32_t t) override { offset_ = (int64_t)t - (int64_t)time(nullptr); save(t); }
  void tick() override {}
private:
  void load();
  void save(uint32_t t);
  std::string state_file_;
  int64_t offset_ = 0;
};
