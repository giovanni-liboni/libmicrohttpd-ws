/*
 * Copyright 2026 Giovanni Liboni, part of libmicrohttpd-ws
 * SPDX-License-Identifier: LGPL-2.1-only
 *
 * Plain FIPS 180-4 SHA-1, written for the WebSocket handshake only.
 */
#include "sha1.h"
#include <string.h>

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void
block (uint32_t h[5], const uint8_t p[64])
{
  uint32_t w[80];
  uint32_t a, b, c, d, e, f, k, t;
  int i;

  for (i = 0; i < 16; i++)
    w[i] = (uint32_t) p[4 * i] << 24 | (uint32_t) p[4 * i + 1] << 16
           | (uint32_t) p[4 * i + 2] << 8 | (uint32_t) p[4 * i + 3];
  for (i = 16; i < 80; i++)
    w[i] = ROL (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

  a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4];
  for (i = 0; i < 80; i++)
  {
    if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
    else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
    else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
    else { f = b ^ c ^ d; k = 0xCA62C1D6; }
    t = ROL (a, 5) + f + e + k + w[i];
    e = d; d = c; c = ROL (b, 30); b = a; a = t;
  }
  h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}


void
mhd_ws_sha1 (const void *data, size_t len, uint8_t digest[20])
{
  uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
  const uint8_t *p = data;
  uint64_t bits = (uint64_t) len * 8;
  uint8_t tail[128];
  size_t rest, tail_len;
  int i;

  for (; len >= 64; len -= 64, p += 64)
    block (h, p);

  /* padding: 0x80, zeros, 64-bit big-endian bit length */
  rest = len;
  memcpy (tail, p, rest);
  tail[rest] = 0x80;
  tail_len = (rest < 56) ? 64 : 128;
  memset (tail + rest + 1, 0, tail_len - rest - 1);
  for (i = 0; i < 8; i++)
    tail[tail_len - 1 - i] = (uint8_t) (bits >> (8 * i));
  block (h, tail);
  if (128 == tail_len)
    block (h, tail + 64);

  for (i = 0; i < 20; i++)
    digest[i] = (uint8_t) (h[i / 4] >> (24 - 8 * (i % 4)));
}
