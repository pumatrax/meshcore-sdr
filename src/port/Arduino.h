// Minimal Arduino API shim so MeshCore's portable sources build on Linux.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>

#define PROGMEM
#define F(s) (s)
#define PSTR(s) (s)
#define HIGH 1
#define LOW 0
#define INPUT 0
#define OUTPUT 1
#define INPUT_PULLUP 2
#ifndef PI
#define PI 3.14159265358979323846
#endif

typedef bool boolean;
typedef uint8_t byte;

unsigned long millis();
unsigned long micros();
void delay(unsigned long ms);
void delayMicroseconds(unsigned int us);
inline void yield() {}

long random(long max);
long random(long min, long max);
void randomSeed(unsigned long seed);

inline void pinMode(int, int) {}
inline void digitalWrite(int, int) {}
inline int digitalRead(int) { return 0; }
inline int analogRead(int) { return 0; }

// Arduino's min/max are macros accepting mixed types; emulate with common_type templates.
template <class A, class B>
constexpr typename std::common_type<A, B>::type min(A a, B b) { return a < b ? a : b; }
template <class A, class B>
constexpr typename std::common_type<A, B>::type max(A a, B b) { return a > b ? a : b; }
template <class T, class L, class H>
constexpr T constrain(T x, L lo, H hi) { return x < lo ? (T)lo : (x > hi ? (T)hi : x); }

#define DEC 10
#define HEX 16

class Print {
public:
  virtual ~Print() {}
  virtual size_t write(uint8_t c) = 0;
  virtual size_t write(const uint8_t* buf, size_t n) {
    size_t k = 0;
    while (n--) k += write(*buf++);
    return k;
  }
  size_t write(const char* s) { return write((const uint8_t*)s, strlen(s)); }
  size_t write(const char* s, size_t n) { return write((const uint8_t*)s, n); }
  virtual void flush() {}

  size_t print(const char* s) { return write(s); }
  size_t print(const std::string& s) { return write(s.c_str()); }
  size_t print(char c) { return write((uint8_t)c); }
  size_t print(unsigned char v, int base = DEC) { return print((unsigned long)v, base); }
  size_t print(int v, int base = DEC) { return print((long)v, base); }
  size_t print(unsigned int v, int base = DEC) { return print((unsigned long)v, base); }
  size_t print(long v, int base = DEC) {
    char b[34]; snprintf(b, sizeof b, base == HEX ? "%lx" : "%ld", v); return write(b);
  }
  size_t print(unsigned long v, int base = DEC) {
    char b[34]; snprintf(b, sizeof b, base == HEX ? "%lx" : "%lu", v); return write(b);
  }
  size_t print(double v, int digits = 2) {
    char b[48]; snprintf(b, sizeof b, "%.*f", digits, v); return write(b);
  }
  template <class T> size_t println(T v) { size_t n = print(v); return n + write("\r\n"); }
  template <class T> size_t println(T v, int f) { size_t n = print(v, f); return n + write("\r\n"); }
  size_t println() { return write("\r\n"); }
  size_t printf(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
    char b[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n < 0) return 0;
    return write((const uint8_t*)b, std::min((size_t)n, sizeof b - 1));
  }
};

class Stream : public Print {
public:
  virtual int available() = 0;
  virtual int read() = 0;
  virtual int peek() { return -1; }
  size_t readBytes(uint8_t* buf, size_t n) {
    size_t k = 0;
    while (k < n) { int c = read(); if (c < 0) break; buf[k++] = (uint8_t)c; }
    return k;
  }
  size_t readBytes(char* buf, size_t n) { return readBytes((uint8_t*)buf, n); }
};

// Console serial: stdout for output, non-blocking stdin for input.
class LinuxSerial : public Stream {
public:
  void begin(unsigned long) {}
  void end() {}
  size_t write(uint8_t c) override;
  size_t write(const uint8_t* buf, size_t n) override;
  using Print::write;
  int available() override;
  int read() override;
  int peek() override;
  void flush() override { fflush(stdout); }
  operator bool() const { return true; }
private:
  int peeked_ = -1;
};
extern LinuxSerial Serial;

// AVR libc number formatting helpers used by some MeshCore sources.
// Like AVR libc: the caller guarantees buf is large enough for the result.
inline char* ltoa(long v, char* buf, int base) {
  char t[40];
  snprintf(t, sizeof t, base == 16 ? "%lx" : "%ld", v);
  return strcpy(buf, t);
}
inline char* ultoa(unsigned long v, char* buf, int base) {
  char t[40];
  snprintf(t, sizeof t, base == 16 ? "%lx" : "%lu", v);
  return strcpy(buf, t);
}
inline char* itoa(int v, char* buf, int base) { return ltoa(v, buf, base); }
inline char* utoa(unsigned v, char* buf, int base) { return ultoa(v, buf, base); }
inline char* dtostrf(double v, signed char width, unsigned char prec, char* buf) {
  sprintf(buf, "%*.*f", width, prec, v);
  return buf;
}
