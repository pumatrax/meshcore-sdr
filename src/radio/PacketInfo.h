// Who a received MeshCore packet is from and to, for the dashboard's packet logs.
// Reads only the clear parts of MeshCore's packet format (Packet.cpp readFrom, Mesh.cpp):
//   header [transport codes] path_len path payload
//   REQ / RESPONSE / TXT_MSG / PATH : dest hash, src hash (PATH_HASH_SIZE = 1 byte each), ...
//   ANON_REQ                        : dest hash, sender public key (32), ...
//   ADVERT                          : public key (32), timestamp, signature (64), app data (name)
//   GRP_TXT / GRP_DATA              : channel hash, ...   (the sender is inside the encryption)
// For flood packets the path holds the repeaters that relayed it so far: the last one is the
// node we heard it from ("via").
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "Utf8.h"

struct PacketWho {
  char from[17] = "";   // hex: 2 chars for a hash, 8 for a public key prefix
  char to[17] = "";     // hex hash, or "#xx" for a channel hash
  char via[7] = "";     // hex of the last path hop (1-3 byte hashes)
  char name[33] = "";   // advert name
};

inline void packetWho(const uint8_t* raw, int len, PacketWho& w) {
  if (len < 2) return;
  uint8_t header = raw[0];
  int route = header & 0x03, type = (header >> 2) & 0x0F;
  int i = 1;
  if (route == 0 || route == 3) i += 4;   // transport codes
  if (i >= len) return;
  uint8_t path_len = raw[i++];
  int hsz = (path_len >> 6) + 1, hcount = path_len & 63;
  if (hsz > 3) return;
  int pbytes = hsz * hcount;
  if (i + pbytes >= len) return;
  if (hcount > 0 && (route == 1 || route == 0))   // flood: last relay
    for (int k = 0; k < hsz; k++) snprintf(w.via + 2 * k, 3, "%02x", raw[i + pbytes - hsz + k]);
  i += pbytes;
  const uint8_t* p = raw + i;
  int n = len - i;
  auto hex = [](char* out, const uint8_t* b, int nb) {
    for (int k = 0; k < nb; k++) snprintf(out + 2 * k, 3, "%02x", b[k]);
  };
  switch (type) {
    case 0x00: case 0x01: case 0x02: case 0x08:   // REQ, RESPONSE, TXT_MSG, PATH
      if (n >= 2) { hex(w.to, p, 1); hex(w.from, p + 1, 1); }
      break;
    case 0x07:   // ANON_REQ
      if (n >= 33) { hex(w.to, p, 1); hex(w.from, p + 1, 4); }
      break;
    case 0x04: {   // ADVERT
      if (n < 32 + 4 + 64 + 1) break;
      hex(w.from, p, 4);
      const uint8_t* ad = p + 100;
      int an = n - 100, k = 1;
      uint8_t flags = ad[0];
      if (flags & 0x10) k += 8;
      if (flags & 0x20) k += 2;
      if (flags & 0x40) k += 2;
      if ((flags & 0x80) && an > k) {
        int nl = an - k;
        if (nl > 32) nl = 32;
        int o = 0;
        for (int c = 0; c < nl; c++)
          if (ad[k + c] >= 0x20 && ad[k + c] != '"' && ad[k + c] != '\\') w.name[o++] = (char)ad[k + c];
        w.name[o] = 0;
        utf8CleanInPlace(w.name);   // the 32-byte cut can split a character
      }
      break;
    }
    case 0x05: case 0x06:   // GRP_TXT, GRP_DATA
      if (n >= 1) { w.to[0] = '#'; hex(w.to + 1, p, 1); }
      break;
    default: break;
  }
}

// The JSON fields for a log entry: ,"from":"..","to":"..","via":"..","name":".." (empty ones left out).
inline void packetWhoJson(const PacketWho& w, char* out, size_t sz) {
  int o = 0;
  out[0] = 0;
  if (w.from[0]) o += snprintf(out + o, sz - o, ",\"from\":\"%s\"", w.from);
  if (w.to[0] && o < (int)sz) o += snprintf(out + o, sz - o, ",\"to\":\"%s\"", w.to);
  if (w.via[0] && o < (int)sz) o += snprintf(out + o, sz - o, ",\"via\":\"%s\"", w.via);
  if (w.name[0] && o < (int)sz) snprintf(out + o, sz - o, ",\"name\":\"%s\"", w.name);
}
