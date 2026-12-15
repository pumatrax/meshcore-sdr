// Minimal subset of Adafruit RTClib used by MeshCore (DateTime formatting).
#pragma once
#include <cstdint>
#include <ctime>

class DateTime {
public:
  DateTime(uint32_t t = 0) : t_(t) {
    time_t tt = (time_t)t;
    gmtime_r(&tt, &tm_);
  }
  uint16_t year() const { return (uint16_t)(tm_.tm_year + 1900); }
  uint8_t month() const { return (uint8_t)(tm_.tm_mon + 1); }
  uint8_t day() const { return (uint8_t)tm_.tm_mday; }
  uint8_t hour() const { return (uint8_t)tm_.tm_hour; }
  uint8_t minute() const { return (uint8_t)tm_.tm_min; }
  uint8_t second() const { return (uint8_t)tm_.tm_sec; }
  uint8_t dayOfTheWeek() const { return (uint8_t)tm_.tm_wday; }
  uint32_t unixtime() const { return t_; }
private:
  uint32_t t_;
  struct tm tm_ {};
};
