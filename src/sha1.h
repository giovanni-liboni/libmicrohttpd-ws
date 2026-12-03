/*
 * Copyright 2026 Giovanni Liboni, part of libmicrohttpd-ws
 * SPDX-License-Identifier: LGPL-2.1-only
 */
#ifndef MHD_WS_SHA1_H
#define MHD_WS_SHA1_H

#include <stddef.h>
#include <stdint.h>

/** SHA-1 of @a len bytes; only used for Sec-WebSocket-Accept (not for security). */
void
mhd_ws_sha1 (const void *data, size_t len, uint8_t digest[20]);

#endif
