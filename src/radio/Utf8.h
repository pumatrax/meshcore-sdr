// Text from the air (advert names, room posts) is whatever bytes the sender put there, and
// MeshCore cuts long text at a byte count, which can split a character in two. The dashboard's
// MQTT client (paho payloadString) drops a whole message that is not valid UTF-8, so every
// string that goes into JSON is passed through here first: invalid bytes are left out.
#pragma once
#include <cstddef>
#include <string>

// Length of the valid UTF-8 character at s (n bytes available), or 0 if it is not one.
inline int utf8CharLen(const unsigned char* s, size_t n) {
  unsigned c = s[0];
  if (c < 0x80) return 1;
  int len;
  unsigned min;
  if ((c & 0xE0) == 0xC0) { len = 2; min = 0x80; c &= 0x1F; }
  else if ((c & 0xF0) == 0xE0) { len = 3; min = 0x800; c &= 0x0F; }
  else if ((c & 0xF8) == 0xF0) { len = 4; min = 0x10000; c &= 0x07; }
  else return 0;
  if (n < (size_t)len) return 0;
  for (int k = 1; k < len; k++) {
    if ((s[k] & 0xC0) != 0x80) return 0;
    c = (c << 6) | (s[k] & 0x3F);
  }
  if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return 0;  // overlong, out of range, surrogate
  return len;
}

inline std::string utf8Clean(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  const unsigned char* s = (const unsigned char*)in.data();
  size_t n = in.size();
  for (size_t i = 0; i < n;) {
    int l = utf8CharLen(s + i, n - i);
    if (l == 0) { i++; continue; }
    out.append(in, i, l);
    i += l;
  }
  return out;
}

// The same, in place, for a NUL-terminated buffer.
inline void utf8CleanInPlace(char* buf) {
  unsigned char* s = (unsigned char*)buf;
  size_t n = 0;
  while (s[n]) n++;
  size_t o = 0;
  for (size_t i = 0; i < n;) {
    int l = utf8CharLen(s + i, n - i);
    if (l == 0) { i++; continue; }
    for (int k = 0; k < l; k++) s[o++] = s[i + k];
    i += l;
  }
  s[o] = 0;
}
