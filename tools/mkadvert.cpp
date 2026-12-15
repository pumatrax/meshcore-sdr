// mkadvert: build a signed MeshCore ADVERT packet (flood, zero hops) and print it as hex.
//   mkadvert <keyfile> <name> [type 1=chat 2=repeater 3=room]
// The keyfile holds a 32-byte seed; it is created from /dev/urandom if missing, so the
// test identity stays the same across runs.
extern "C" {
#include "ed_25519.h"
}
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

int main(int argc, char** argv) {
  if (argc < 3) { fprintf(stderr, "usage: mkadvert <keyfile> <name> [type]\n"); return 2; }
  unsigned char seed[32], pub[32], prv[64], sig[64];
  FILE* f = fopen(argv[1], "rb");
  if (!f || fread(seed, 1, 32, f) != 32) {
    if (f) fclose(f);
    FILE* r = fopen("/dev/urandom", "rb");
    if (!r || fread(seed, 1, 32, r) != 32) { fprintf(stderr, "no entropy\n"); return 1; }
    fclose(r);
    f = fopen(argv[1], "wb");
    if (!f) { perror(argv[1]); return 1; }
    fwrite(seed, 1, 32, f);
    fclose(f);
    fprintf(stderr, "created new identity in %s\n", argv[1]);
  } else {
    fclose(f);
  }
  ed25519_create_keypair(pub, prv, seed);

  int type = argc > 3 ? atoi(argv[3]) : 1;
  std::vector<uint8_t> app;
  app.push_back((uint8_t)(0x80 | (type & 0x0F)));          // ADV_NAME_MASK | type
  for (const char* p = argv[2]; *p; p++) app.push_back((uint8_t)*p);

  uint32_t ts = (uint32_t)time(nullptr);
  std::vector<uint8_t> msg(pub, pub + 32);
  for (int i = 0; i < 4; i++) msg.push_back((uint8_t)(ts >> (8 * i)));   // little-endian, as on the MCUs
  msg.insert(msg.end(), app.begin(), app.end());
  ed25519_sign(sig, msg.data(), msg.size(), pub, prv);

  std::vector<uint8_t> pkt;
  pkt.push_back((uint8_t)((0x04 << 2) | 0x01));            // PAYLOAD_TYPE_ADVERT, ROUTE_TYPE_FLOOD, v1
  pkt.push_back(0x00);                                      // path_len: 0 hops
  pkt.insert(pkt.end(), pub, pub + 32);
  for (int i = 0; i < 4; i++) pkt.push_back((uint8_t)(ts >> (8 * i)));
  pkt.insert(pkt.end(), sig, sig + 64);
  pkt.insert(pkt.end(), app.begin(), app.end());

  fprintf(stderr, "advert: name='%s' type=%d key=%02x%02x%02x%02x.. ts=%u len=%zu\n",
          argv[2], type, pub[0], pub[1], pub[2], pub[3], ts, pkt.size());
  for (uint8_t b : pkt) printf("%02x", b);
  printf("\n");
  return 0;
}
