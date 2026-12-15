// Subset of the CayenneLPP encoder (ElectronicCats API) used by MeshCore repeaters.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <vector>

#define LPP_DIGITAL_INPUT 0
#define LPP_ANALOG_INPUT 2
#define LPP_TEMPERATURE 103
#define LPP_RELATIVE_HUMIDITY 104
#define LPP_BAROMETRIC_PRESSURE 115
#define LPP_VOLTAGE 116
#define LPP_CURRENT 117
#define LPP_GPS 136

class CayenneLPP {
public:
  explicit CayenneLPP(size_t size) : max_(size) { buf_.reserve(size); }
  void reset() { buf_.clear(); }
  uint8_t getSize() const { return (uint8_t)buf_.size(); }
  uint8_t* getBuffer() { return buf_.data(); }
  const uint8_t* getBuffer() const { return buf_.data(); }

  uint8_t addVoltage(uint8_t ch, float v) { return add(ch, LPP_VOLTAGE, (int32_t)std::lround(v * 100), 2); }
  uint8_t addCurrent(uint8_t ch, float a) { return add(ch, LPP_CURRENT, (int32_t)std::lround(a * 1000), 2); }
  uint8_t addTemperature(uint8_t ch, float c) { return add(ch, LPP_TEMPERATURE, (int32_t)std::lround(c * 10), 2); }
  uint8_t addRelativeHumidity(uint8_t ch, float rh) { return add(ch, LPP_RELATIVE_HUMIDITY, (int32_t)std::lround(rh * 2), 1); }
  uint8_t addBarometricPressure(uint8_t ch, float hpa) { return add(ch, LPP_BAROMETRIC_PRESSURE, (int32_t)std::lround(hpa * 10), 2); }
  uint8_t addAnalogInput(uint8_t ch, float v) { return add(ch, LPP_ANALOG_INPUT, (int32_t)std::lround(v * 100), 2); }
  uint8_t addDigitalInput(uint8_t ch, uint32_t v) { return add(ch, LPP_DIGITAL_INPUT, (int32_t)v, 1); }
  uint8_t addGPS(uint8_t ch, float lat, float lon, float alt) {
    if (buf_.size() + 11 > max_) return 0;
    buf_.push_back(ch); buf_.push_back(LPP_GPS);
    put((int32_t)std::lround(lat * 10000), 3); put((int32_t)std::lround(lon * 10000), 3);
    put((int32_t)std::lround(alt * 100), 3);
    return (uint8_t)buf_.size();
  }

private:
  uint8_t add(uint8_t ch, uint8_t type, int32_t v, int n) {
    if (buf_.size() + 2 + n > max_) return 0;
    buf_.push_back(ch); buf_.push_back(type);
    put(v, n);
    return (uint8_t)buf_.size();
  }
  void put(int32_t v, int n) {
    for (int i = n - 1; i >= 0; i--) buf_.push_back((uint8_t)((uint32_t)v >> (8 * i)));
  }
  size_t max_;
  std::vector<uint8_t> buf_;
};
