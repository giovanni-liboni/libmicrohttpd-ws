/*
 * Copyright 2016-2026 Giovanni Liboni, part of libmicrohttpd-ws
 * SPDX-License-Identifier: LGPL-2.1-only
 */

/**
 * @file mhd_ws.c
 * @brief RFC 6455 server on top of the libmicrohttpd >= 1.0 upgrade API.
 *
 * Design (same as the original 0.9.26 fork): one reader thread per WebSocket,
 * blocking socket, callbacks on that thread, a mutex per connection for writes.
 * Locking order: server lock, then a connection's send lock.
 */
#include "mhd_ws.h"
#include "sha1.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* Apple: SO_NOSIGPIPE is set on the socket instead */
#endif

#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
#define DEFAULT_MAX_MESSAGE (16u * 1024 * 1024)
#define SEND_TIMEOUT_SEC 30

/* internal marker: answer a Close frame that had no status code with an empty Close */
#define CLOSE_EMPTY 1005

enum opcode
{
  OP_CONT = 0x0, OP_TEXT = 0x1, OP_BINARY = 0x2,
  OP_CLOSE = 0x8, OP_PING = 0x9, OP_PONG = 0xA
};

struct mhd_ws_server
{
  pthread_mutex_t lock;
  pthread_cond_t idle;
  struct mhd_ws_conn *head;
  unsigned int count;     /* reader threads alive */
  unsigned int pending;   /* 101 queued, upgrade handler not called yet */
  bool stopping;
  bool destroyed;         /* destroy returned; the last pending upgrade frees */
  size_t max_message_size;
};

struct mhd_ws_conn
{
  struct mhd_ws_conn *prev, *next;
  struct mhd_ws_server *ws;
  MHD_socket sock;
  struct MHD_UpgradeResponseHandle *urh;
  char *extra;            /* bytes MHD read past the HTTP request */
  size_t extra_len, extra_pos;
  mhd_ws_message_cb on_message;
  mhd_ws_close_cb on_close;
  void *cls;
  pthread_mutex_t send_lock;
  bool close_sent;        /* guarded by send_lock */
};

struct upgrade_req
{
  struct mhd_ws_server *ws;
  mhd_ws_message_cb on_message;
  mhd_ws_close_cb on_close;
  void *cls;
};


/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

/* Strict UTF-8: no overlongs, no surrogates, nothing above U+10FFFF. */
static bool
utf8_valid (const uint8_t *s, size_t n)
{
  size_t i = 0;

  while (i < n)
  {
    uint8_t c = s[i];
    size_t need, k;
    uint32_t cp, min;

    if (c < 0x80) { i++; continue; }
    if (0xC0 == (c & 0xE0)) { need = 1; cp = c & 0x1F; min = 0x80; }
    else if (0xE0 == (c & 0xF0)) { need = 2; cp = c & 0x0F; min = 0x800; }
    else if (0xF0 == (c & 0xF8)) { need = 3; cp = c & 0x07; min = 0x10000; }
    else return false;
    if (n - i - 1 < need)
      return false;
    for (k = 1; k <= need; k++)
    {
      if (0x80 != (s[i + k] & 0xC0))
        return false;
      cp = (cp << 6) | (s[i + k] & 0x3F);
    }
    if ( (cp < min) || (cp > 0x10FFFF) || ((cp >= 0xD800) && (cp <= 0xDFFF)) )
      return false;
    i += need + 1;
  }
  return true;
}


/* Case-insensitive search of @a token in a comma-separated header value. */
static bool
has_token (const char *value, const char *token)
{
  size_t tlen = strlen (token);

  while (NULL != value && '\0' != *value)
  {
    const char *end;
    size_t len;

    while (' ' == *value || '\t' == *value || ',' == *value)
      value++;
    end = strchr (value, ',');
    len = (NULL != end) ? (size_t) (end - value) : strlen (value);
    while (len > 0 && (' ' == value[len - 1] || '\t' == value[len - 1]))
      len--;
    if ( (len == tlen) && (0 == strncasecmp (value, token, tlen)) )
      return true;
    value = end;
  }
  return false;
}


/* base64(sha1(key + GUID)) -> 28 chars + NUL */
static void
accept_key (const char *key, char out[29])
{
  static const char b64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  char buf[24 + sizeof (WS_GUID)];
  uint8_t d[21]; /* 20 digest bytes + 1 pad byte for the last group */
  int i, o = 0;

  memcpy (buf, key, 24);
  memcpy (buf + 24, WS_GUID, sizeof (WS_GUID) - 1);
  mhd_ws_sha1 (buf, 24 + sizeof (WS_GUID) - 1, d);
  d[20] = 0;
  for (i = 0; i < 21; i += 3)
  {
    uint32_t v = (uint32_t) d[i] << 16 | (uint32_t) d[i + 1] << 8 | d[i + 2];
    out[o++] = b64[(v >> 18) & 63];
    out[o++] = b64[(v >> 12) & 63];
    out[o++] = b64[(v >> 6) & 63];
    out[o++] = b64[v & 63];
  }
  out[27] = '='; /* 20 bytes encode to 27 chars + one '=' */
  out[28] = '\0';
}


static int
send_all (MHD_socket sock, const uint8_t *p, size_t n)
{
  while (n > 0)
  {
    ssize_t r = send (sock, p, n, MSG_NOSIGNAL);

    if (r > 0) { p += r; n -= (size_t) r; continue; }
    if ( (r < 0) && (EINTR == errno) )
      continue;
    return -1;
  }
  return 0;
}


/* Caller holds conn->send_lock. Server frames are never masked. */
static int
send_frame_locked (struct mhd_ws_conn *conn, int op,
                   const void *data, size_t len)
{
  uint8_t h[10];
  size_t hl;
  int i;

  if (conn->close_sent)
    return -1;
  h[0] = (uint8_t) (0x80 | op);
  if (len <= 125) { h[1] = (uint8_t) len; hl = 2; }
  else if (len <= 0xFFFF)
  {
    h[1] = 126; h[2] = (uint8_t) (len >> 8); h[3] = (uint8_t) len; hl = 4;
  }
  else
  {
    h[1] = 127;
    for (i = 0; i < 8; i++)
      h[2 + i] = (uint8_t) ((uint64_t) len >> (56 - 8 * i));
    hl = 10;
  }
  if (0 != send_all (conn->sock, h, hl))
    return -1;
  return (len > 0) ? send_all (conn->sock, data, len) : 0;
}


static int
send_frame (struct mhd_ws_conn *conn, int op, const void *data, size_t len)
{
  int ret;

  pthread_mutex_lock (&conn->send_lock);
  ret = send_frame_locked (conn, op, data, len);
  pthread_mutex_unlock (&conn->send_lock);
  return ret;
}


/* Send a Close frame once; after it no other frame is sent. */
static int
send_close (struct mhd_ws_conn *conn, uint16_t code)
{
  uint8_t body[2] = { (uint8_t) (code >> 8), (uint8_t) code };
  int ret;

  pthread_mutex_lock (&conn->send_lock);
  /* fails with -1 if a Close was already sent */
  ret = send_frame_locked (conn, OP_CLOSE, body,
                           (CLOSE_EMPTY == code) ? 0 : 2);
  conn->close_sent = true;
  pthread_mutex_unlock (&conn->send_lock);
  return ret;
}


static bool
close_sent (struct mhd_ws_conn *conn)
{
  bool v;

  pthread_mutex_lock (&conn->send_lock);
  v = conn->close_sent;
  pthread_mutex_unlock (&conn->send_lock);
  return v;
}


/* Read exactly @a n bytes, first from what MHD already read. 0 ok, -1 EOF/error. */
static int
rd (struct mhd_ws_conn *conn, void *buf, size_t n)
{
  uint8_t *p = buf;

  while (n > 0)
  {
    ssize_t r;

    if (conn->extra_pos < conn->extra_len)
    {
      size_t k = conn->extra_len - conn->extra_pos;

      if (k > n)
        k = n;
      memcpy (p, conn->extra + conn->extra_pos, k);
      conn->extra_pos += k;
      p += k;
      n -= k;
      continue;
    }
    r = recv (conn->sock, p, n, 0);
    if (r > 0) { p += r; n -= (size_t) r; continue; }
    if ( (r < 0) && (EINTR == errno) )
      continue;
    return -1;
  }
  return 0;
}


static void
unmask (uint8_t *p, size_t n, const uint8_t mask[4])
{
  size_t i;

  for (i = 0; i < n; i++)
    p[i] ^= mask[i & 3];
}


/* Validate a received Close payload; return the code to answer with. */
static uint16_t
close_reply (const uint8_t *p, size_t len)
{
  uint16_t code;

  if (0 == len)
    return CLOSE_EMPTY;
  if (1 == len)
    return MHD_WS_CLOSE_PROTOCOL_ERROR;
  code = (uint16_t) (p[0] << 8 | p[1]);
  if (! ( ((code >= 1000) && (code <= 1003)) ||
          ((code >= 1007) && (code <= 1014)) ||
          ((code >= 3000) && (code <= 4999)) ))
    return MHD_WS_CLOSE_PROTOCOL_ERROR;
  if (! utf8_valid (p + 2, len - 2))
    return MHD_WS_CLOSE_INVALID_PAYLOAD;
  return code;
}


/**
 * Frame loop. Returns the Close code to send (0: peer is gone, send nothing).
 */
static uint16_t
read_loop (struct mhd_ws_conn *conn)
{
  const size_t max = conn->ws->max_message_size;
  uint8_t *msg = NULL;
  size_t msg_len = 0;
  int msg_op = 0;          /* OP_TEXT/OP_BINARY while a fragmented message is open */
  uint16_t ret;

  for (;;)
  {
    uint8_t h[2], ext[8], mask[4];
    uint64_t len;
    bool fin;
    int op, i;

    if (0 != rd (conn, h, 2)) { ret = 0; break; }
    fin = 0 != (h[0] & 0x80);
    op = h[0] & 0x0F;
    len = h[1] & 0x7F;
    /* no extension is negotiated, so RSV bits must be 0; clients must mask */
    if ( (0 != (h[0] & 0x70)) || (0 == (h[1] & 0x80)) )
    { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    if (126 == len)
    {
      if (0 != rd (conn, ext, 2)) { ret = 0; break; }
      len = (uint64_t) ext[0] << 8 | ext[1];
    }
    else if (127 == len)
    {
      if (0 != rd (conn, ext, 8)) { ret = 0; break; }
      len = 0;
      for (i = 0; i < 8; i++)
        len = (len << 8) | ext[i];
      if (0 != (len >> 63)) { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    }
    if (0 != rd (conn, mask, 4)) { ret = 0; break; }

    if (op >= 0x8)
    {
      uint8_t pl[125];

      if ( (op > OP_PONG) || (! fin) || (len > 125) )
      { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
      if (0 != rd (conn, pl, (size_t) len)) { ret = 0; break; }
      unmask (pl, (size_t) len, mask);
      if (OP_PING == op)
        (void) send_frame (conn, OP_PONG, pl, (size_t) len);
      if (OP_CLOSE == op)
      {
        ret = close_reply (pl, (size_t) len);
        break;
      }
      continue;
    }

    if (OP_CONT == op)
    {
      if (0 == msg_op) { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    }
    else if ( (OP_TEXT == op) || (OP_BINARY == op) )
    {
      if (0 != msg_op) { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
      msg_op = op;
    }
    else
    { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }

    if (len > (uint64_t) (max - msg_len))
    { ret = MHD_WS_CLOSE_MESSAGE_TOO_BIG; break; }
    if (len > 0)
    {
      uint8_t *grown = realloc (msg, msg_len + (size_t) len);

      if (NULL == grown) { ret = MHD_WS_CLOSE_INTERNAL_ERROR; break; }
      msg = grown;
      if (0 != rd (conn, msg + msg_len, (size_t) len)) { ret = 0; break; }
      unmask (msg + msg_len, (size_t) len, mask);
      msg_len += (size_t) len;
    }
    if (! fin)
      continue;

    if ( (OP_TEXT == msg_op) && (! utf8_valid (msg, msg_len)) )
    { ret = MHD_WS_CLOSE_INVALID_PAYLOAD; break; }
    /* after our Close, incoming data is discarded (RFC 6455, 5.5.1) */
    if (! close_sent (conn))
      conn->on_message (conn->cls, conn,
                        (OP_TEXT == msg_op) ? MHD_WS_TEXT : MHD_WS_BINARY,
                        (NULL != msg) ? (const void *) msg : (const void *) "",
                        msg_len);
    free (msg);
    msg = NULL;
    msg_len = 0;
    msg_op = 0;
  }
  free (msg);
  return ret;
}


static void
free_server (struct mhd_ws_server *ws)
{
  pthread_cond_destroy (&ws->idle);
  pthread_mutex_destroy (&ws->lock);
  free (ws);
}


/* One queued handshake is over (handled or failed). */
static void
pending_done_locked (struct mhd_ws_server *ws, bool *free_it)
{
  ws->pending--;
  *free_it = ws->destroyed && (0 == ws->pending);
}


/* Lingering close: closing with unread input sends a TCP RST, which can make
   the client drop our Close frame. Stop writing, then read until EOF (bounded). */
static void
drain (struct mhd_ws_conn *conn)
{
  struct timeval tv = { 1, 0 };
  char scratch[4096];
  int i;

  (void) shutdown (conn->sock, SHUT_WR);
  (void) setsockopt (conn->sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
  for (i = 0; i < 256; i++)
    if (recv (conn->sock, scratch, sizeof (scratch), 0) <= 0)
      break;
}


static void *
reader (void *arg)
{
  struct mhd_ws_conn *conn = arg;
  struct mhd_ws_server *ws = conn->ws;
  uint16_t code;

  code = read_loop (conn);
  if (0 != code)
  {
    (void) send_close (conn, code);
    drain (conn);
  }
  if (NULL != conn->on_close)
    conn->on_close (conn->cls, conn);

  /* unlink first, so broadcast/destroy never touch a closed socket */
  pthread_mutex_lock (&ws->lock);
  if (NULL != conn->prev) conn->prev->next = conn->next;
  else ws->head = conn->next;
  if (NULL != conn->next) conn->next->prev = conn->prev;
  pthread_mutex_unlock (&ws->lock);

  (void) MHD_upgrade_action (conn->urh, MHD_UPGRADE_ACTION_CLOSE);

  pthread_mutex_lock (&ws->lock);
  ws->count--;
  pthread_cond_broadcast (&ws->idle);
  pthread_mutex_unlock (&ws->lock);   /* ws may be freed by destroy after this */

  pthread_mutex_destroy (&conn->send_lock);
  free (conn->extra);
  free (conn);
  return NULL;
}


static void
setup_socket (MHD_socket sock)
{
  int one = 1;
  int flags = fcntl (sock, F_GETFL);
  struct timeval tv = { SEND_TIMEOUT_SEC, 0 };

  /* MHD hands over a non-blocking socket; the reader thread wants blocking I/O */
  if ( (-1 != flags) && (0 != (flags & O_NONBLOCK)) )
    (void) fcntl (sock, F_SETFL, flags & ~O_NONBLOCK);
  /* these may fail on non-TCP sockets (e.g. HTTPS socketpair): harmless */
  (void) setsockopt (sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof (one));
  /* a client that stops reading must not block senders (and broadcast) forever */
  (void) setsockopt (sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof (tv));
#ifdef SO_NOSIGPIPE
  (void) setsockopt (sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof (one));
#endif
}


/* MHD_UpgradeHandler: runs on an MHD thread, must not block. */
static void
on_upgraded (void *cls,
             struct MHD_Connection *connection,
             void *req_cls,
             const char *extra_in,
             size_t extra_in_size,
             MHD_socket sock,
             struct MHD_UpgradeResponseHandle *urh)
{
  struct upgrade_req *req = cls;
  struct mhd_ws_server *ws = req->ws;
  struct mhd_ws_conn *conn = calloc (1, sizeof (*conn));
  pthread_attr_t attr;
  pthread_t tid;
  bool free_it, started = false;

  (void) connection;
  (void) req_cls;
  if (NULL != conn)
  {
    conn->ws = ws;
    conn->sock = sock;
    conn->urh = urh;
    conn->on_message = req->on_message;
    conn->on_close = req->on_close;
    conn->cls = req->cls;
    if (extra_in_size > 0)
    {
      conn->extra = malloc (extra_in_size);
      if (NULL != conn->extra)
      {
        memcpy (conn->extra, extra_in, extra_in_size);
        conn->extra_len = extra_in_size;
      }
    }
    if ( (extra_in_size > 0) && (NULL == conn->extra) )
    {
      free (conn);
      conn = NULL;
    }
    else if (0 != pthread_mutex_init (&conn->send_lock, NULL))
    {
      free (conn->extra);
      free (conn);
      conn = NULL;
    }
  }
  free (req);

  pthread_mutex_lock (&ws->lock);
  pending_done_locked (ws, &free_it);
  if ( (NULL != conn) && (! ws->stopping) )
  {
    setup_socket (sock);
    pthread_attr_init (&attr);
    pthread_attr_setdetachstate (&attr, PTHREAD_CREATE_DETACHED);
    /* linked before the thread starts, so its unlink always finds it */
    conn->next = ws->head;
    if (NULL != ws->head)
      ws->head->prev = conn;
    ws->head = conn;
    ws->count++;
    started = (0 == pthread_create (&tid, &attr, &reader, conn));
    pthread_attr_destroy (&attr);
    if (! started)
    {
      ws->head = conn->next;
      if (NULL != ws->head)
        ws->head->prev = NULL;
      ws->count--;
    }
  }
  pthread_mutex_unlock (&ws->lock);

  if (! started)
  {
    /* the client already got the 101: tell it why it is dropped (1001 Going Away);
       best effort, the socket is still non-blocking here */
    static const uint8_t going_away[] = { 0x80 | OP_CLOSE, 2, 0x03, 0xE9 };

    (void) send (sock, going_away, sizeof (going_away), MSG_NOSIGNAL);
    if (NULL != conn)
    {
      pthread_mutex_destroy (&conn->send_lock);
      free (conn->extra);
      free (conn);
    }
    (void) MHD_upgrade_action (urh, MHD_UPGRADE_ACTION_CLOSE);
  }
  if (free_it)
    free_server (ws);
}


static enum MHD_Result
queue_error (struct MHD_Connection *connection, unsigned int status)
{
  struct MHD_Response *r = MHD_create_response_empty (MHD_RF_NONE);
  enum MHD_Result ret;

  if (NULL == r)
    return MHD_NO;
  if ( (MHD_HTTP_UPGRADE_REQUIRED == status) &&
       (MHD_YES != MHD_add_response_header (r,
                                            MHD_HTTP_HEADER_SEC_WEBSOCKET_VERSION,
                                            "13")) )
  {
    MHD_destroy_response (r);
    return MHD_NO;
  }
  ret = MHD_queue_response (connection, status, r);
  MHD_destroy_response (r);
  return ret;
}


static bool
upgrade_headers_ok (struct MHD_Connection *connection)
{
  return has_token (MHD_lookup_connection_value (connection, MHD_HEADER_KIND,
                                                 MHD_HTTP_HEADER_UPGRADE),
                    "websocket")
         && has_token (MHD_lookup_connection_value (connection, MHD_HEADER_KIND,
                                                    MHD_HTTP_HEADER_CONNECTION),
                       "upgrade");
}


/* ------------------------------------------------------------------ */
/* public API                                                         */
/* ------------------------------------------------------------------ */

struct mhd_ws_server *
mhd_ws_server_create (size_t max_message_size)
{
  struct mhd_ws_server *ws = calloc (1, sizeof (*ws));

  if (NULL == ws)
    return NULL;
  if (0 != pthread_mutex_init (&ws->lock, NULL))
  {
    free (ws);
    return NULL;
  }
  if (0 != pthread_cond_init (&ws->idle, NULL))
  {
    pthread_mutex_destroy (&ws->lock);
    free (ws);
    return NULL;
  }
  ws->max_message_size = (0 != max_message_size) ? max_message_size
                                                 : DEFAULT_MAX_MESSAGE;
  return ws;
}


void
mhd_ws_server_destroy (struct mhd_ws_server *ws)
{
  struct mhd_ws_conn *c;
  bool free_now;

  if (NULL == ws)
    return;
  pthread_mutex_lock (&ws->lock);
  ws->stopping = true;
  for (c = ws->head; NULL != c; c = c->next)
  {
    (void) send_close (c, MHD_WS_CLOSE_GOING_AWAY);
    (void) shutdown (c->sock, SHUT_RDWR); /* wakes the reader thread */
  }
  while (ws->count > 0)
    pthread_cond_wait (&ws->idle, &ws->lock);
  /* a 101 still in flight would call on_upgraded later: let it free ws */
  free_now = (0 == ws->pending);
  ws->destroyed = ! free_now;
  pthread_mutex_unlock (&ws->lock);
  if (free_now)
    free_server (ws);
}


bool
mhd_ws_is_upgrade_request (struct MHD_Connection *connection,
                           const char *method)
{
  return (NULL != connection) && (NULL != method)
         && (0 == strcmp (method, MHD_HTTP_METHOD_GET))
         && upgrade_headers_ok (connection);
}


enum MHD_Result
mhd_ws_upgrade (struct mhd_ws_server *ws,
                struct MHD_Connection *connection,
                mhd_ws_message_cb on_message,
                mhd_ws_close_cb on_close,
                void *cls)
{
  const char *key, *version;
  char accept[29];
  struct upgrade_req *req;
  struct MHD_Response *r;
  enum MHD_Result ret;
  bool free_it;

  if ( (NULL == ws) || (NULL == connection) || (NULL == on_message) )
    return MHD_NO;
  if (! upgrade_headers_ok (connection))
    return queue_error (connection, MHD_HTTP_BAD_REQUEST);
  version = MHD_lookup_connection_value (connection, MHD_HEADER_KIND,
                                         MHD_HTTP_HEADER_SEC_WEBSOCKET_VERSION);
  if ( (NULL == version) || (0 != strcmp (version, "13")) )
    return queue_error (connection, MHD_HTTP_UPGRADE_REQUIRED);
  key = MHD_lookup_connection_value (connection, MHD_HEADER_KIND,
                                     MHD_HTTP_HEADER_SEC_WEBSOCKET_KEY);
  /* a base64-encoded 16-byte nonce is always 24 chars */
  if ( (NULL == key) || (24 != strlen (key)) )
    return queue_error (connection, MHD_HTTP_BAD_REQUEST);
  accept_key (key, accept);

  req = malloc (sizeof (*req));
  if (NULL == req)
    return MHD_NO;
  req->ws = ws;
  req->on_message = on_message;
  req->on_close = on_close;
  req->cls = cls;

  pthread_mutex_lock (&ws->lock);
  if (ws->stopping)
  {
    pthread_mutex_unlock (&ws->lock);
    free (req);
    return queue_error (connection, MHD_HTTP_SERVICE_UNAVAILABLE);
  }
  ws->pending++;
  pthread_mutex_unlock (&ws->lock);

  /* shortcut: if MHD fails to send the 101, on_upgraded never runs and req
     (a few bytes) leaks and destroy leaves ws allocated; upgrade if it matters */
  r = MHD_create_response_for_upgrade (&on_upgraded, req);
  ret = MHD_NO;
  if ( (NULL != r) &&
       (MHD_YES == MHD_add_response_header (r, MHD_HTTP_HEADER_UPGRADE,
                                            "websocket")) &&
       (MHD_YES == MHD_add_response_header (r,
                                            MHD_HTTP_HEADER_SEC_WEBSOCKET_ACCEPT,
                                            accept)) )
    ret = MHD_queue_response (connection, MHD_HTTP_SWITCHING_PROTOCOLS, r);
  if (NULL != r)
    MHD_destroy_response (r);
  if (MHD_YES != ret)
  {
    pthread_mutex_lock (&ws->lock);
    pending_done_locked (ws, &free_it);
    pthread_mutex_unlock (&ws->lock);
    free (req);
    if (free_it)
      free_server (ws);
  }
  return ret;
}


int
mhd_ws_send (struct mhd_ws_conn *conn,
             enum mhd_ws_type type,
             const void *data,
             size_t len)
{
  if ( (NULL == conn) || ((NULL == data) && (len > 0)) ||
       ((MHD_WS_TEXT != type) && (MHD_WS_BINARY != type)) )
    return -1;
  return send_frame (conn, (int) type, data, len);
}


int
mhd_ws_broadcast (struct mhd_ws_server *ws,
                  enum mhd_ws_type type,
                  const void *data,
                  size_t len)
{
  struct mhd_ws_conn *c;
  int n = 0;

  if (NULL == ws)
    return 0;
  /* shortcut: sends one by one under the server lock, so a slow client delays
     the others by up to SEND_TIMEOUT_SEC; use a per-connection queue if that hurts */
  pthread_mutex_lock (&ws->lock);
  for (c = ws->head; NULL != c; c = c->next)
    if (0 == mhd_ws_send (c, type, data, len))
      n++;
  pthread_mutex_unlock (&ws->lock);
  return n;
}


int
mhd_ws_close (struct mhd_ws_conn *conn,
              uint16_t code)
{
  if (NULL == conn)
    return -1;
  /* shortcut: no timeout waiting for the client's Close answer; a client that
     never answers keeps its thread until TCP drops or the server is destroyed */
  return send_close (conn, code);
}
