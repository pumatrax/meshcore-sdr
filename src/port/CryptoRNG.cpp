// Linux replacement for rweather Crypto's RNG.cpp: the kernel CSPRNG backs RNGClass.
#include <RNG.h>
#include <cstdio>
#include <cstdlib>

RNGClass RNG;

RNGClass::RNGClass() : credits(0), firstSave(0), initialized(1), trngPending(0), timer(0), timeout(0), count(0), trngPosn(0) {}
RNGClass::~RNGClass() {}
void RNGClass::begin(const char*) {}
void RNGClass::addNoiseSource(NoiseSource&) {}
void RNGClass::setAutoSaveTime(uint16_t) {}
void RNGClass::rand(uint8_t* data, size_t len) {
  FILE* f = fopen("/dev/urandom", "rb");
  size_t got = f ? fread(data, 1, len, f) : 0;
  if (f) fclose(f);
  if (got != len) { fprintf(stderr, "FATAL: /dev/urandom unavailable\n"); abort(); }
}
bool RNGClass::available(size_t) const { return true; }
void RNGClass::stir(const uint8_t*, size_t, unsigned int) {}
void RNGClass::save() {}
void RNGClass::loop() {}
void RNGClass::destroy() {}
