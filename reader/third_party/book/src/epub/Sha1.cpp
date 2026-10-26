// Minimal SHA-1 (FIPS 180-1) -- see Sha1.h for why it is vendored.

#include "Sha1.h"

#include <string.h>

namespace freeink {
namespace book {

namespace {

inline uint32_t rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

// One 64-byte block into the running state. h0..h4 are the chaining values.
void sha1Block(const uint8_t* p, uint32_t h[5]) {
  uint32_t w[80];
  for (int i = 0; i < 16; ++i) {
    w[i] = (static_cast<uint32_t>(p[i * 4]) << 24) |
           (static_cast<uint32_t>(p[i * 4 + 1]) << 16) |
           (static_cast<uint32_t>(p[i * 4 + 2]) << 8) | static_cast<uint32_t>(p[i * 4 + 3]);
  }
  for (int i = 16; i < 80; ++i) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

  uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
  for (int i = 0; i < 80; ++i) {
    uint32_t f, k;
    if (i < 20) {
      f = (b & c) | ((~b) & d);
      k = 0x5A827999u;
    } else if (i < 40) {
      f = b ^ c ^ d;
      k = 0x6ED9EBA1u;
    } else if (i < 60) {
      f = (b & c) | (b & d) | (c & d);
      k = 0x8F1BBCDCu;
    } else {
      f = b ^ c ^ d;
      k = 0xCA62C1D6u;
    }
    const uint32_t tmp = rotl(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = rotl(b, 30);
    b = a;
    a = tmp;
  }
  h[0] += a;
  h[1] += b;
  h[2] += c;
  h[3] += d;
  h[4] += e;
}

}  // namespace

void sha1(const void* data, size_t len, uint8_t out[20]) {
  uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  const uint8_t* p = static_cast<const uint8_t*>(data);

  size_t rest = len;
  while (rest >= 64) {
    sha1Block(p, h);
    p += 64;
    rest -= 64;
  }

  // Final block(s): the tail, a 0x80 byte, zero padding, and the 64-bit
  // big-endian bit count -- spilling into a second block when the tail is
  // 56 bytes or longer.
  uint8_t tail[128];
  memset(tail, 0, sizeof(tail));
  if (rest != 0) memcpy(tail, p, rest);
  tail[rest] = 0x80;
  const size_t blocks = rest + 1 + 8 > 64 ? 2 : 1;
  const uint64_t bits = static_cast<uint64_t>(len) * 8u;
  for (int i = 7; i >= 0; --i) {
    tail[blocks * 64 - 8 + i] = static_cast<uint8_t>(bits >> ((7 - i) * 8));
  }
  sha1Block(tail, h);
  if (blocks == 2) sha1Block(tail + 64, h);

  for (int i = 0; i < 5; ++i) {
    out[i * 4] = static_cast<uint8_t>(h[i] >> 24);
    out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
    out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
  }
}

}  // namespace book
}  // namespace freeink
