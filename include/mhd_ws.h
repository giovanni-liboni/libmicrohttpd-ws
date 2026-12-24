/*
 * Copyright 2016-2026 Giovanni Liboni, part of libmicrohttpd-ws
 *
 * This library is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License version 2.1.
 * See the LICENSE file for details.
 */

/**
 * @file mhd_ws.h
 * @brief WebSocket (RFC 6455) server support on top of GNU libmicrohttpd >= 1.0,
 *        built on the official "upgrade" API.
 *
 * Usage:
 *  1. create one mhd_ws_server with mhd_ws_server_create(), giving the callbacks;
 *  2. start the MHD daemon with MHD_ALLOW_UPGRADE and an internal thread
 *     (e.g. MHD_USE_INTERNAL_POLLING_THREAD or MHD_USE_THREAD_PER_CONNECTION);
 *  3. in the access handler, if mhd_ws_is_upgrade_request() is true,
 *     optionally set *req_cls to per-connection data, and return mhd_ws_upgrade();
 *  4. to stop: mhd_ws_server_shutdown(), MHD_stop_daemon(), mhd_ws_server_destroy().
 *
 * Per-connection data is MHD's own req_cls: whatever the access handler leaves
 * in *req_cls is passed to the callbacks. The application owns it and frees it
 * in its MHD_OPTION_NOTIFY_COMPLETED callback, which MHD calls after on_close
 * (and also when the 101 could not be sent and the connection never opened).
 * The library allocates nothing per request, so a failed handshake leaks nothing.
 *
 * Each mhd_ws_server has one I/O thread that serves all its connections with
 * poll(). The callbacks run on that thread: they must not block, or every
 * connection waits (hand slow work to your own threads).
 * mhd_ws_send(), mhd_ws_broadcast() and mhd_ws_close() only queue frames,
 * never block on the network, and can be called from any thread.
 *
 * Limits are set per server with struct mhd_ws_options. A producer that sends
 * faster than a client reads should pace itself with mhd_ws_queued_bytes().
 */
#ifndef MHD_WS_H
#define MHD_WS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <microhttpd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Public functions; the library is built with hidden visibility otherwise. */
#if defined(__GNUC__) || defined(__clang__)
#define MHD_WS_API __attribute__ ((visibility ("default")))
#else
#define MHD_WS_API
#endif

/** Type of a data message. */
enum mhd_ws_type
{
  MHD_WS_TEXT = 1,
  MHD_WS_BINARY = 2
};

/** Close status codes (RFC 6455, section 7.4.1). */
enum mhd_ws_close_code
{
  MHD_WS_CLOSE_NORMAL = 1000,
  MHD_WS_CLOSE_GOING_AWAY = 1001,
  MHD_WS_CLOSE_PROTOCOL_ERROR = 1002,
  MHD_WS_CLOSE_UNSUPPORTED_DATA = 1003,
  MHD_WS_CLOSE_INVALID_PAYLOAD = 1007,
  MHD_WS_CLOSE_POLICY_VIOLATION = 1008,
  MHD_WS_CLOSE_MESSAGE_TOO_BIG = 1009,
  MHD_WS_CLOSE_INTERNAL_ERROR = 1011
};

/** What happens when a frame does not fit in a connection's send queue. */
enum mhd_ws_queue_full
{
  /** Drop the connection as too slow (the frame is not sent). Default. */
  MHD_WS_QUEUE_FULL_CLOSE = 0,
  /** Drop only the frame: the send fails with -1, the connection stays open. */
  MHD_WS_QUEUE_FULL_REJECT = 1
};

/**
 * Server settings. Zero-initialize it and set what you need:
 * every field left at 0 takes its default.
 */
struct mhd_ws_options
{
  /** Largest message accepted from a client, across fragments; bigger closes
      with 1009. Default 16 MiB. */
  size_t max_message_size;
  /** Bytes that may wait in one connection's send queue, including the frame
      being written. Each frame counts its size on the wire plus a fixed
      overhead for its bookkeeping (64 bytes on 64-bit systems), so many tiny
      frames cannot hold far more memory than this. A single bigger message is
      still accepted into an empty queue. Default 4 MiB. */
  size_t max_queue_bytes;
  /** After the server's Close is written: how long the client has to answer;
      also how long to wait for EOF afterwards, and the grace period of
      mhd_ws_server_destroy(). Default 5000 ms. */
  unsigned int close_timeout_ms;
  /** A queued write that makes no progress for this long drops the
      connection. Default 30000 ms. */
  unsigned int send_timeout_ms;
  /** Policy when a frame does not fit in the queue. Default CLOSE. */
  enum mhd_ws_queue_full on_queue_full;
  /** With no input from a client for this long, the server sends a Ping;
      still nothing for as long again (no Pong, no data), the connection is
      dropped. Catches dead peers and clients that connect and stay silent.
      Default 30000 ms. */
  unsigned int idle_timeout_ms;
};

/** Registry of the open WebSocket connections (used for broadcast and shutdown). */
struct mhd_ws_server;

/** One open WebSocket connection. Valid until its close callback returns. */
struct mhd_ws_conn;

/**
 * Called on the server's I/O thread for every complete message.
 * Text messages are already validated as UTF-8.
 * @a data is only valid during the call.
 */
typedef void
(*mhd_ws_message_cb)(void *cls,
                     struct mhd_ws_conn *conn,
                     void *req_cls,
                     enum mhd_ws_type type,
                     const void *data,
                     size_t len);

/**
 * Called exactly once when the connection is gone, on the server's I/O thread.
 * After it returns, @a conn must not be used anymore. @a req_cls is still
 * valid here; MHD's NOTIFY_COMPLETED callback (where you free it) comes later.
 */
typedef void
(*mhd_ws_close_cb)(void *cls,
                   struct mhd_ws_conn *conn,
                   void *req_cls);

/**
 * Create the WebSocket registry and start its I/O thread.
 * @param on_message required
 * @param on_close optional
 * @param cls passed to both callbacks (server-wide; per-connection data is req_cls)
 * @param options settings, copied; NULL for all defaults
 * @return NULL on invalid arguments or out of resources
 */
MHD_WS_API struct mhd_ws_server *
mhd_ws_server_create (mhd_ws_message_cb on_message,
                      mhd_ws_close_cb on_close,
                      void *cls,
                      const struct mhd_ws_options *options);

/**
 * Close every open connection (code 1001, unsent data is dropped; at most
 * close_timeout_ms) and stop the I/O thread. Handshakes arriving later are
 * refused (503) or dropped with 1001. Call it BEFORE MHD_stop_daemon(), and
 * never from a callback. Idempotent.
 */
MHD_WS_API void
mhd_ws_server_shutdown (struct mhd_ws_server *ws);

/**
 * Free the registry (calls mhd_ws_server_shutdown() first if needed).
 * Call it AFTER MHD_stop_daemon(): until then, MHD may still run the upgrade
 * handler of a handshake that was in flight, which uses the registry.
 */
MHD_WS_API void
mhd_ws_server_destroy (struct mhd_ws_server *ws);

/**
 * Whether the request is a WebSocket opening handshake
 * (GET with "Upgrade: websocket" and an "upgrade" token in "Connection").
 * @param method the method given to the access handler
 */
MHD_WS_API bool
mhd_ws_is_upgrade_request (struct MHD_Connection *connection,
                           const char *method);

/**
 * Answer the opening handshake. Call it from the access handler and return its result.
 * Queues "101 Switching Protocols" on success, or "400 Bad Request" /
 * "426 Upgrade Required" when the handshake is invalid or the version is not 13,
 * or "503 Service Unavailable" after mhd_ws_server_shutdown().
 * The value the access handler leaves in *req_cls becomes the connection's req_cls.
 * It does not check the Origin header: to stop other sites' pages from
 * connecting with the user's cookies, check it before calling this.
 */
MHD_WS_API enum MHD_Result
mhd_ws_upgrade (struct mhd_ws_server *ws,
                struct MHD_Connection *connection);

/**
 * Queue one message, sent as a single frame. Thread-safe, never blocks on the network.
 * @return 0 if queued; -1 if the connection is closing or gone, out of memory,
 *         or its queue is full (see mhd_ws_options.on_queue_full)
 */
MHD_WS_API int
mhd_ws_send (struct mhd_ws_conn *conn,
             enum mhd_ws_type type,
             const void *data,
             size_t len);

/**
 * Queue one message for every open connection; the frame is built once.
 * A client counts as open once its upgrade handler ran, which libmicrohttpd does
 * just after sending the 101: a client that only just connected may miss it.
 * Thread-safe, never blocks on the network.
 * @return the number of connections it was queued for
 */
MHD_WS_API int
mhd_ws_broadcast (struct mhd_ws_server *ws,
                  enum mhd_ws_type type,
                  const void *data,
                  size_t len);

/**
 * Bytes queued for @a conn and not written yet (like a browser's bufferedAmount),
 * counted as for max_queue_bytes: each frame with its overhead.
 * Use it for backpressure: stop producing for a connection while it is high.
 * Thread-safe.
 */
MHD_WS_API size_t
mhd_ws_queued_bytes (struct mhd_ws_conn *conn);

/**
 * Start the closing handshake: queue a Close frame with @a code after the
 * messages already queued. Nothing is sent after it. The close callback runs
 * once the client answers, after close_timeout_ms, or when the socket drops.
 * @return 0 on success, -1 if already closing
 */
MHD_WS_API int
mhd_ws_close (struct mhd_ws_conn *conn,
              uint16_t code);

#ifdef __cplusplus
}
#endif

#endif /* MHD_WS_H */
