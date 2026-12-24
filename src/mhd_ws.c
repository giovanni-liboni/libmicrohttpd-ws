/*
 * Copyright 2016-2026 Giovanni Liboni, part of libmicrohttpd-ws
 * SPDX-License-Identifier: LGPL-2.1-only
 */

/**
 * @file mhd_ws.c
 * @brief RFC 6455 server on top of the libmicrohttpd >= 1.0 upgrade API.
 *
 * Design: one I/O thread per mhd_ws_server runs a poll() loop over every
 * WebSocket socket (non-blocking) plus a self-pipe used to wake it up.
 *  - input is buffered per connection and parsed frame by frame as it arrives;
 *  - output goes through a queue per connection; any thread may enqueue,
 *    only the I/O thread writes; frames are built once and shared (refcounted);
 *  - timeouts (stalled writes, closing handshake, shutdown) are deadlines that
 *    bound the poll() wait.
 * The callbacks run on the I/O thread: a slow callback delays every connection.
 * One mutex (ws->lock) guards everything other threads can touch.
 */
#include "mhd_ws.h"
#include "sha1.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* Apple: SO_NOSIGPIPE is set on the socket instead */
#endif

#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
/* defaults for the zero fields of struct mhd_ws_options */
#define DEFAULT_MAX_MESSAGE (16u * 1024 * 1024)
#define DEFAULT_MAX_QUEUE (4u * 1024 * 1024)
#define DEFAULT_CLOSE_TIMEOUT_MS 5000
#define DEFAULT_SEND_TIMEOUT_MS 30000
#define DEFAULT_IDLE_TIMEOUT_MS 30000
/* bytes read per recv(); at most READ_ROUNDS reads per connection per loop */
#define READ_CHUNK 4096
#define READ_ROUNDS 16

/* internal marker: answer a Close frame that had no status code with an empty Close */
#define CLOSE_EMPTY 1005

enum opcode
{
  OP_CONT = 0x0, OP_TEXT = 0x1, OP_BINARY = 0x2,
  OP_CLOSE = 0x8, OP_PING = 0x9, OP_PONG = 0xA
};

struct mhd_ws_server
{
  pthread_mutex_t lock;   /* guards this struct and every connection's queue/flags */
  pthread_t io;
  int wake[2];            /* self-pipe to wake the I/O thread */
  bool wake_pending;      /* a byte is in the pipe already */
  struct mhd_ws_conn *head;
  bool stopping;
  bool joined;            /* shutdown finished: the I/O thread is gone */
  mhd_ws_message_cb on_message;
  mhd_ws_close_cb on_close;
  void *cls;
  uint64_t stop_deadline; /* when stopping: drop what is left at this time (ms) */
  struct mhd_ws_options opt; /* every field set (defaults applied) */
};

struct mhd_ws_conn
{
  struct mhd_ws_conn *prev, *next;
  struct mhd_ws_server *ws;
  MHD_socket sock;
  struct MHD_UpgradeResponseHandle *urh;
  void *req_cls;          /* the application's per-request pointer */

  /* I/O thread only */
  uint8_t *rbuf;          /* received bytes not parsed yet */
  size_t rlen, rcap;
  size_t rneed;           /* bytes the frame at the start of rbuf needs */
  uint64_t rskip;         /* payload bytes to drop unread (an oversized frame) */
  uint8_t *msg;           /* data of the message being assembled */
  size_t msg_len, msg_cap;
  int msg_op;             /* OP_TEXT/OP_BINARY while a fragmented message is open */
  bool fresh;             /* rbuf holds bytes MHD read past the request */
  bool input_done;        /* peer sent Close, or a protocol error: input is drained */
  bool lingering;         /* closing handshake done: waiting for EOF */
  bool relayed;           /* MHD's TLS socketpair, not the client's TCP socket */
  uint64_t deadline;      /* closing/linger deadline (ms), 0 = none */
  uint64_t last_rx;       /* when input last arrived (ms) */
  bool ping_sent;         /* idle: our Ping is out, any input clears it */

  /* guarded by ws->lock */
  struct qnode *qhead, *qtail;
  size_t queued_bytes;    /* frame_cost of all queued frames, including the one being written */
  size_t wr_off;          /* bytes of qhead already written */
  uint64_t last_progress; /* last write progress, or when the queue became non-empty */
  bool close_queued;      /* a Close is queued or written: nothing else is accepted */
  bool close_written;
  bool hard_close;        /* server stopping: drop the socket right after the Close */
  bool dead;              /* give up: the I/O thread finishes it */
};

/* A complete frame, shared by every queue it is in. */
struct frame
{
  atomic_uint refs;
  int op;
  size_t len;
  uint8_t data[];
};

struct qnode
{
  struct qnode *next;
  struct frame *frame;
};

/* Memory one queued frame costs beyond its bytes: the node, the frame header,
   and about one allocator header for each. Charged to max_queue_bytes, so that
   many tiny frames (Pongs to a flood of empty Pings) cannot hold far more heap
   than the limit says. */
#define FRAME_OVERHEAD (sizeof (struct qnode) + sizeof (struct frame) + 2 * 16)

/* What a queued frame counts against max_queue_bytes. */
static size_t
frame_cost (const struct frame *f)
{
  return f->len + FRAME_OVERHEAD;
}



/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static uint64_t
now_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;
}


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


/* Build a server frame (never masked). NULL on out of memory. */
static struct frame *
frame_new (int op, const void *data, size_t len)
{
  struct frame *f;
  size_t hl = (len <= 125) ? 2 : (len <= 0xFFFF) ? 4 : 10;
  int i;

  if (len > SIZE_MAX - FRAME_OVERHEAD - hl) /* frame_cost must not overflow */
    return NULL;
  f = malloc (sizeof (*f) + hl + len);
  if (NULL == f)
    return NULL;
  atomic_init (&f->refs, 1);
  f->op = op;
  f->len = hl + len;
  f->data[0] = (uint8_t) (0x80 | op);
  if (2 == hl)
    f->data[1] = (uint8_t) len;
  else if (4 == hl)
  {
    f->data[1] = 126;
    f->data[2] = (uint8_t) (len >> 8);
    f->data[3] = (uint8_t) len;
  }
  else
  {
    f->data[1] = 127;
    for (i = 0; i < 8; i++)
      f->data[2 + i] = (uint8_t) ((uint64_t) len >> (56 - 8 * i));
  }
  if (len > 0)
    memcpy (f->data + hl, data, len);
  return f;
}


static void
frame_unref (struct frame *f)
{
  if (1 == atomic_fetch_sub (&f->refs, 1))
    free (f);
}


static struct frame *
close_frame_new (uint16_t code)
{
  uint8_t body[2] = { (uint8_t) (code >> 8), (uint8_t) code };

  return frame_new (OP_CLOSE, body, (CLOSE_EMPTY == code) ? 0 : 2);
}


static void
wake_locked (struct mhd_ws_server *ws)
{
  if (ws->wake_pending)
    return;
  ws->wake_pending = true;
  if (write (ws->wake[1], "x", 1) < 0)
  {
    /* pipe full: a wake-up is already pending */
  }
}


/* Drop queued frames; with keep_partial, a frame already half written stays
   (cutting it would corrupt the stream). */
static void
discard_queue_locked (struct mhd_ws_conn *conn, bool keep_partial)
{
  struct qnode *keep = NULL;
  struct qnode *n = conn->qhead;

  if (keep_partial && (NULL != n) && (conn->wr_off > 0))
  {
    keep = n;
    n = n->next;
    keep->next = NULL;
  }
  while (NULL != n)
  {
    struct qnode *next = n->next;

    frame_unref (n->frame);
    free (n);
    n = next;
  }
  conn->qhead = keep;
  conn->qtail = keep;
  conn->queued_bytes = (NULL != keep) ? frame_cost (keep->frame) : 0;
  if (NULL == keep)
    conn->wr_off = 0;
}


/* Give up on the connection; the I/O thread finishes it. */
static void
kill_locked (struct mhd_ws_conn *conn)
{
  if (conn->dead)
    return;
  conn->dead = true;
  discard_queue_locked (conn, false);
  wake_locked (conn->ws);
}


/**
 * Queue a frame. A Close frame is the last one accepted.
 * Over opt.max_queue_bytes, the frame is rejected and, with the CLOSE policy,
 * the connection is dropped as too slow. Close frames are never rejected.
 * @return 0 if queued, -1 otherwise
 */
static int
enqueue_locked (struct mhd_ws_conn *conn, struct frame *f)
{
  struct qnode *n;
  size_t pending = conn->queued_bytes;
  const size_t cap = conn->ws->opt.max_queue_bytes;
  const size_t cost = frame_cost (f);

  if (conn->close_queued || conn->dead)
    return -1;
  /* no subtraction from the cap: pending may already exceed it (one big message) */
  if ( (OP_CLOSE != f->op) && (pending > 0) &&
       ( (pending >= cap) || (cost > cap - pending) ) )
  {
    if (MHD_WS_QUEUE_FULL_CLOSE == conn->ws->opt.on_queue_full)
      kill_locked (conn);
    return -1;
  }
  n = malloc (sizeof (*n));
  if (NULL == n)
    return -1;
  atomic_fetch_add (&f->refs, 1);
  n->frame = f;
  n->next = NULL;
  if (NULL != conn->qtail)
    conn->qtail->next = n;
  else
  {
    conn->qhead = n;
    conn->last_progress = now_ms (); /* the write-stall clock starts now */
  }
  conn->qtail = n;
  conn->queued_bytes += cost;
  if (OP_CLOSE == f->op)
    conn->close_queued = true;
  wake_locked (conn->ws);
  return 0;
}


/* Queue a Close frame (no-op if one is already queued). */
static int
enqueue_close_locked (struct mhd_ws_conn *conn, uint16_t code)
{
  struct frame *f;
  int ret;

  if (conn->close_queued || conn->dead)
    return -1;
  f = close_frame_new (code);
  if (NULL == f)
  {
    kill_locked (conn); /* cannot close cleanly: drop it */
    return -1;
  }
  ret = enqueue_locked (conn, f);
  frame_unref (f);
  return ret;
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
 * Parse the complete frames at the start of rbuf and run the callbacks.
 * Sets conn->rneed to the bytes the next frame needs.
 * @return 0 to go on, or the Close code to answer with (input is over)
 */
static uint16_t
process_input (struct mhd_ws_conn *conn)
{
  struct mhd_ws_server *ws = conn->ws;
  const size_t max = ws->opt.max_message_size;
  size_t off = 0;
  uint16_t ret = 0;

  conn->rneed = 2;
  while (0 == ret)
  {
    uint8_t *p = conn->rbuf + off;
    size_t avail = conn->rlen - off;
    size_t hl;
    uint64_t len;
    bool fin, discard;
    int op, i;
    const uint8_t *data;
    size_t data_len;

    if (conn->rskip > 0)
    {
      size_t n = (conn->rskip < avail) ? (size_t) conn->rskip : avail;

      off += n;
      conn->rskip -= n;
      if (conn->rskip > 0)
      {
        conn->rneed = 1;
        break;
      }
      continue;
    }
    if (avail < 2)
    {
      conn->rneed = 2;
      break;
    }
    fin = 0 != (p[0] & 0x80);
    op = p[0] & 0x0F;
    len = p[1] & 0x7F;
    /* no extension is negotiated, so RSV bits must be 0; clients must mask */
    if ( (0 != (p[0] & 0x70)) || (0 == (p[1] & 0x80)) )
    { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    hl = (126 == len) ? 8 : (127 == len) ? 14 : 6; /* header + 4-byte mask */
    if (avail < hl)
    {
      conn->rneed = hl;
      break;
    }
    if (126 == len)
      len = (uint64_t) p[2] << 8 | p[3];
    else if (127 == len)
    {
      len = 0;
      for (i = 0; i < 8; i++)
        len = (len << 8) | p[2 + i];
      if (0 != (len >> 63)) { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    }

    /* checked before the payload arrives, so rbuf never outgrows the limits */
    if (op >= 0x8)
    {
      if ( (op > OP_PONG) || (! fin) || (len > 125) )
      { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    }
    else if (OP_CONT == op)
    {
      if (0 == conn->msg_op) { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    }
    else if ( (OP_TEXT == op) || (OP_BINARY == op) )
    {
      if (0 != conn->msg_op) { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    }
    else
    { ret = MHD_WS_CLOSE_PROTOCOL_ERROR; break; }
    if ( (op < 0x8) && (len > (uint64_t) (max - conn->msg_len)) )
    {
      /* Answer 1009 but keep reading: drop this payload unbuffered, discard
         what follows (our Close is out) and wait for the client's Close.
         Closing with its upload unread would reset the connection, and
         through MHD's TLS relay there is no lingering close to prevent it. */
      pthread_mutex_lock (&ws->lock);
      (void) enqueue_close_locked (conn, MHD_WS_CLOSE_MESSAGE_TOO_BIG);
      pthread_mutex_unlock (&ws->lock);
      free (conn->msg);
      conn->msg = NULL;
      conn->msg_len = conn->msg_cap = 0;
      /* continuation frames of this message must still parse */
      conn->msg_op = fin ? 0 : ((OP_CONT == op) ? conn->msg_op : op);
      off += hl;
      conn->rskip = len;
      continue;
    }
    if ((uint64_t) (avail - hl) < len)
    {
      conn->rneed = hl + (size_t) len;
      break;
    }

    p += hl;
    unmask (p, (size_t) len, p - 4);
    off += hl + (size_t) len;

    if (op >= 0x8)
    {
      if (OP_PING == op)
      {
        struct frame *pong = frame_new (OP_PONG, p, (size_t) len);

        if (NULL != pong)
        {
          pthread_mutex_lock (&ws->lock);
          (void) enqueue_locked (conn, pong);
          pthread_mutex_unlock (&ws->lock);
          frame_unref (pong);
        }
      }
      else if (OP_CLOSE == op)
        ret = close_reply (p, (size_t) len);
      continue;
    }

    if (OP_CONT != op)
      conn->msg_op = op;
    if (fin && (0 == conn->msg_len))
    {
      /* whole message in one frame (the common case): no copy */
      data = p;
      data_len = (size_t) len;
    }
    else
    {
      if (len > 0)
      {
        if (conn->msg_len + (size_t) len > conn->msg_cap)
        {
          /* double the capacity: a message sent as many tiny fragments must
             cost O(n) copying, not O(n^2) (msg_len + len <= max, checked above) */
          size_t cap = (conn->msg_cap > 0) ? 2 * conn->msg_cap : 4096;
          uint8_t *grown;

          if (cap < conn->msg_len + (size_t) len)
            cap = conn->msg_len + (size_t) len;
          if (cap > max)
            cap = max;
          grown = realloc (conn->msg, cap);
          if (NULL == grown) { ret = MHD_WS_CLOSE_INTERNAL_ERROR; break; }
          conn->msg = grown;
          conn->msg_cap = cap;
        }
        memcpy (conn->msg + conn->msg_len, p, (size_t) len);
        conn->msg_len += (size_t) len;
      }
      if (! fin)
        continue;
      data = conn->msg;
      data_len = conn->msg_len;
    }

    if ( (OP_TEXT == conn->msg_op) && (! utf8_valid (data, data_len)) )
    { ret = MHD_WS_CLOSE_INVALID_PAYLOAD; break; }
    /* after our Close, incoming data is discarded (RFC 6455, 5.5.1) */
    pthread_mutex_lock (&ws->lock);
    discard = conn->close_queued;
    pthread_mutex_unlock (&ws->lock);
    if (! discard)
      ws->on_message (ws->cls, conn, conn->req_cls,
                        (OP_TEXT == conn->msg_op) ? MHD_WS_TEXT : MHD_WS_BINARY,
                        (NULL != data) ? (const void *) data : (const void *) "",
                        data_len);
    free (conn->msg);
    conn->msg = NULL;
    conn->msg_len = conn->msg_cap = 0;
    conn->msg_op = 0;
  }
  if (off > 0)
  {
    memmove (conn->rbuf, conn->rbuf + off, conn->rlen - off);
    conn->rlen -= off;
  }
  return ret;
}


/* Parse what is buffered; on the end of input, answer with a Close. */
static void
consume (struct mhd_ws_conn *conn)
{
  uint16_t code;

  /* re-parsing a frame that cannot be complete yet would make a large frame
     arriving in small pieces cost O(n^2) */
  if (conn->rlen < conn->rneed)
    return;
  code = process_input (conn);
  /* give back the memory of a large frame once it is consumed */
  if ( (conn->rcap > 2 * READ_CHUNK) && (conn->rlen <= READ_CHUNK) )
  {
    uint8_t *small = realloc (conn->rbuf, READ_CHUNK);

    if (NULL != small)
    {
      conn->rbuf = small;
      conn->rcap = READ_CHUNK;
    }
  }
  if (0 == code)
    return;
  conn->input_done = true;
  conn->rlen = 0;
  pthread_mutex_lock (&conn->ws->lock);
  (void) enqueue_close_locked (conn, code); /* no-op if ours is already out */
  pthread_mutex_unlock (&conn->ws->lock);
}


/* Read what is available. @return false if the peer is gone */
static bool
handle_readable (struct mhd_ws_conn *conn)
{
  int round;

  for (round = 0; round < READ_ROUNDS; round++)
  {
    uint8_t scratch[READ_CHUNK];
    uint8_t *dst = scratch;
    size_t room = sizeof (scratch);
    ssize_t r;

    if (! conn->input_done)
    {
      size_t want = conn->rlen + READ_CHUNK;

      if (want < conn->rneed)
        want = conn->rneed;
      if (want > conn->rcap)
      {
        uint8_t *grown = realloc (conn->rbuf, want);

        if (NULL == grown)
          return false;
        conn->rbuf = grown;
        conn->rcap = want;
      }
      dst = conn->rbuf + conn->rlen;
      room = conn->rcap - conn->rlen;
    }
    r = recv (conn->sock, dst, room, 0);
    if (r > 0)
    {
      if (! conn->input_done)
      {
        conn->rlen += (size_t) r;
        consume (conn);
      }
      continue; /* after the closing handshake, input is just discarded */
    }
    if ( (r < 0) &&
         ((EAGAIN == errno) || (EWOULDBLOCK == errno) || (EINTR == errno)) )
      return true;
    return false; /* EOF or error */
  }
  return true;
}


/* Write queued frames until the socket would block. @return false on error */
static bool
flush_locked (struct mhd_ws_conn *conn, uint64_t now)
{
  while (NULL != conn->qhead)
  {
    struct qnode *n = conn->qhead;
    struct frame *f = n->frame;
    ssize_t r = send (conn->sock, f->data + conn->wr_off, f->len - conn->wr_off,
                      MSG_NOSIGNAL);

    if (r <= 0)
    {
      if ( (0 == r) || (EAGAIN == errno) || (EWOULDBLOCK == errno) ||
           (EINTR == errno) )
        return true;
      return false;
    }
    conn->wr_off += (size_t) r;
    conn->last_progress = now;
    if (conn->wr_off < f->len)
      continue;
    conn->qhead = n->next;
    if (NULL == conn->qhead)
      conn->qtail = NULL;
    conn->queued_bytes -= frame_cost (f);
    conn->wr_off = 0;
    if (OP_CLOSE == f->op)
      conn->close_written = true;
    frame_unref (f);
    free (n);
  }
  return true;
}


/* Closing handshake and timeouts. @return false if the connection is over */
static bool
update_state_locked (struct mhd_ws_conn *conn, uint64_t now)
{
  const struct mhd_ws_options *opt = &conn->ws->opt;

  if (conn->dead)
    return false;
  /* no subtraction: last_progress (set by enqueue) may be later than now */
  if ( (NULL != conn->qhead) &&
       (now >= conn->last_progress + opt->send_timeout_ms) )
    return false; /* client stopped reading */
  if (conn->ws->stopping && (now >= conn->ws->stop_deadline))
    return false;
  if (! conn->close_queued)
  {
    /* idle: Ping after idle_timeout_ms without input; still silent after
       as long again, the client is gone (or ignores us): drop it */
    if (now >= conn->last_rx + 2 * (uint64_t) opt->idle_timeout_ms)
      return false;
    if ( (! conn->ping_sent) && (now >= conn->last_rx + opt->idle_timeout_ms) )
    {
      struct frame *ping = frame_new (OP_PING, NULL, 0);

      if (NULL != ping)
      {
        (void) enqueue_locked (conn, ping);
        frame_unref (ping);
      }
      conn->ping_sent = true;
    }
  }
  if (! conn->close_written)
    return true;
  if (conn->hard_close)
    return false;
  if (! conn->input_done)
  {
    /* our Close is out: wait for the client's */
    if (0 == conn->deadline)
      conn->deadline = now + opt->close_timeout_ms;
    return now < conn->deadline;
  }
  if (conn->relayed)
    return false; /* MHD flushes our data and closes TLS; a half-close would
                     not reach the client, which waits for us to close first */
  if (! conn->lingering)
  {
    /* Lingering close: closing with unread input sends a TCP RST, which can
       make the client drop our Close. Stop writing, read until EOF. */
    conn->lingering = true;
    conn->deadline = now + opt->close_timeout_ms;
    (void) shutdown (conn->sock, SHUT_WR);
  }
  return now < conn->deadline;
}


static void
finish (struct mhd_ws_conn *conn)
{
  struct mhd_ws_server *ws = conn->ws;

  if (NULL != ws->on_close)
    ws->on_close (ws->cls, conn, conn->req_cls);
  pthread_mutex_lock (&ws->lock);
  if (NULL != conn->prev) conn->prev->next = conn->next;
  else ws->head = conn->next;
  if (NULL != conn->next) conn->next->prev = conn->prev;
  discard_queue_locked (conn, false);
  pthread_mutex_unlock (&ws->lock);
  (void) MHD_upgrade_action (conn->urh, MHD_UPGRADE_ACTION_CLOSE);
  free (conn->rbuf);
  free (conn->msg);
  free (conn);
}


static void *
io_thread (void *arg)
{
  struct mhd_ws_server *ws = arg;
  struct pollfd *fds = NULL;
  struct mhd_ws_conn **conns = NULL;
  size_t cap = 0;

  for (;;)
  {
    struct mhd_ws_conn *c;
    uint64_t now = now_ms (), next = UINT64_MAX;
    size_t n = 1, i, count = 0;
    int timeout;

    pthread_mutex_lock (&ws->lock);
    if (ws->stopping && (NULL == ws->head))
    {
      pthread_mutex_unlock (&ws->lock);
      break;
    }
    for (c = ws->head; NULL != c; c = c->next)
      count++;
    if (count + 1 > cap)
    {
      struct pollfd *f2 = realloc (fds, (count + 1) * sizeof (*fds));
      struct mhd_ws_conn **c2;

      if (NULL != f2)
        fds = f2;
      c2 = realloc (conns, (count + 1) * sizeof (*conns));
      if (NULL != c2)
        conns = c2;
      if ( (NULL != f2) && (NULL != c2) )
        cap = count + 1;
    }
    fds[0].fd = ws->wake[0];
    fds[0].events = POLLIN;
    fds[0].revents = 0;
    /* shortcut: if growing the arrays failed, the newest connections wait for
       the next round; fine unless memory is exhausted for long */
    for (c = ws->head; (NULL != c) && (n < cap); c = c->next)
    {
      fds[n].fd = c->sock;
      fds[n].events = POLLIN;
      if ( (NULL != c->qhead) && ! c->dead)
      {
        fds[n].events |= POLLOUT;
        if (c->last_progress + ws->opt.send_timeout_ms < next)
          next = c->last_progress + ws->opt.send_timeout_ms;
      }
      fds[n].revents = 0;
      if ( (0 != c->deadline) && (c->deadline < next) )
        next = c->deadline;
      if (! c->close_queued)
      {
        uint64_t idle = c->last_rx + (c->ping_sent ? 2 : 1)
                        * (uint64_t) ws->opt.idle_timeout_ms;

        if (idle < next)
          next = idle;
      }
      if (c->dead || c->fresh)
        next = now;
      conns[n++] = c;
    }
    if (ws->stopping && (ws->stop_deadline < next))
      next = ws->stop_deadline;
    pthread_mutex_unlock (&ws->lock);

    if (UINT64_MAX == next)
      timeout = -1;
    else if (next <= now)
      timeout = 0;
    else
      timeout = (next - now > INT_MAX) ? INT_MAX : (int) (next - now);
    (void) poll (fds, (nfds_t) n, timeout);

    if (0 != (fds[0].revents & POLLIN))
    {
      char buf[64];

      /* drain first, then clear: a wake-up after the clear writes a new byte */
      while (read (ws->wake[0], buf, sizeof (buf)) > 0)
        ;
      pthread_mutex_lock (&ws->lock);
      ws->wake_pending = false;
      pthread_mutex_unlock (&ws->lock);
    }

    now = now_ms ();
    for (i = 1; i < n; i++)
    {
      bool alive = true;

      c = conns[i];
      if (c->fresh)
      {
        c->fresh = false;
        if (c->rlen > 0)
          consume (c);
      }
      if (0 != (fds[i].revents & POLLIN))
      {
        c->last_rx = now;
        c->ping_sent = false;
      }
      if (0 != (fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
        alive = handle_readable (c);
      pthread_mutex_lock (&ws->lock);
      if (alive && (NULL != c->qhead) && ! c->dead)
        alive = flush_locked (c, now);
      if (alive)
        alive = update_state_locked (c, now);
      pthread_mutex_unlock (&ws->lock);
      if (! alive)
        finish (c);
    }
  }
  free (fds);
  free (conns);
  return NULL;
}


static void
free_server (struct mhd_ws_server *ws)
{
  close (ws->wake[0]);
  close (ws->wake[1]);
  pthread_mutex_destroy (&ws->lock);
  free (ws);
}




static void
setup_socket (MHD_socket sock)
{
  int one = 1;
  int flags = fcntl (sock, F_GETFL);

  if ( (-1 != flags) && (0 == (flags & O_NONBLOCK)) )
    (void) fcntl (sock, F_SETFL, flags | O_NONBLOCK);
  /* may fail on non-TCP sockets (e.g. HTTPS socketpair): harmless */
  (void) setsockopt (sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof (one));
#ifdef SO_NOSIGPIPE
  (void) setsockopt (sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof (one));
#endif
}


static bool
is_tcp (MHD_socket sock)
{
  struct sockaddr_storage a;
  socklen_t len = sizeof (a);

  if (0 != getsockname (sock, (struct sockaddr *) &a, &len))
    return true; /* unknown: keep the TCP behaviour (lingering close) */
  return (AF_INET == a.ss_family) || (AF_INET6 == a.ss_family);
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
  struct mhd_ws_server *ws = cls;
  struct mhd_ws_conn *conn = calloc (1, sizeof (*conn));
  bool started = false;

  (void) connection;
  if (NULL != conn)
  {
    conn->ws = ws;
    conn->sock = sock;
    conn->urh = urh;
    conn->req_cls = req_cls;
    conn->relayed = ! is_tcp (sock);
    conn->last_rx = now_ms ();
    if (extra_in_size > 0)
    {
      /* bytes MHD read past the request: parsed first, as if just received */
      conn->rbuf = malloc (extra_in_size);
      if (NULL == conn->rbuf)
      {
        free (conn);
        conn = NULL;
      }
      else
      {
        memcpy (conn->rbuf, extra_in, extra_in_size);
        conn->rlen = conn->rcap = extra_in_size;
        conn->fresh = true;
      }
    }
  }
  pthread_mutex_lock (&ws->lock);
  if ( (NULL != conn) && (! ws->stopping) )
  {
    setup_socket (sock);
    conn->next = ws->head;
    if (NULL != ws->head)
      ws->head->prev = conn;
    ws->head = conn;
    wake_locked (ws);
    started = true;
  }
  pthread_mutex_unlock (&ws->lock);

  if (! started)
  {
    /* the client already got the 101: tell it why it is dropped (1001 Going Away);
       best effort, the socket is non-blocking */
    static const uint8_t going_away[] = { 0x80 | OP_CLOSE, 2, 0x03, 0xE9 };

    (void) send (sock, going_away, sizeof (going_away), MSG_NOSIGNAL);
    if (NULL != conn)
    {
      free (conn->rbuf);
      free (conn);
    }
    (void) MHD_upgrade_action (urh, MHD_UPGRADE_ACTION_CLOSE);
  }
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

static int
make_pipe_nonblocking (int fds[2])
{
  int i;

  if (0 != pipe (fds))
    return -1;
  for (i = 0; i < 2; i++)
  {
    int fl = fcntl (fds[i], F_GETFL);

    if ( (-1 == fl) || (-1 == fcntl (fds[i], F_SETFL, fl | O_NONBLOCK)) ||
         (-1 == fcntl (fds[i], F_SETFD, FD_CLOEXEC)) )
    {
      close (fds[0]);
      close (fds[1]);
      return -1;
    }
  }
  return 0;
}


struct mhd_ws_server *
mhd_ws_server_create (mhd_ws_message_cb on_message,
                      mhd_ws_close_cb on_close,
                      void *cls,
                      const struct mhd_ws_options *options)
{
  struct mhd_ws_server *ws;

  if (NULL == on_message)
    return NULL;
  if ( (NULL != options) &&
       (MHD_WS_QUEUE_FULL_CLOSE != options->on_queue_full) &&
       (MHD_WS_QUEUE_FULL_REJECT != options->on_queue_full) )
    return NULL;
  ws = calloc (1, sizeof (*ws));
  if (NULL == ws)
    return NULL;
  ws->on_message = on_message;
  ws->on_close = on_close;
  ws->cls = cls;
  if (NULL != options)
    ws->opt = *options;
  if (0 == ws->opt.max_message_size)
    ws->opt.max_message_size = DEFAULT_MAX_MESSAGE;
  if (0 == ws->opt.max_queue_bytes)
    ws->opt.max_queue_bytes = DEFAULT_MAX_QUEUE;
  if (0 == ws->opt.close_timeout_ms)
    ws->opt.close_timeout_ms = DEFAULT_CLOSE_TIMEOUT_MS;
  if (0 == ws->opt.send_timeout_ms)
    ws->opt.send_timeout_ms = DEFAULT_SEND_TIMEOUT_MS;
  if (0 == ws->opt.idle_timeout_ms)
    ws->opt.idle_timeout_ms = DEFAULT_IDLE_TIMEOUT_MS;
  if (0 != make_pipe_nonblocking (ws->wake))
  {
    free (ws);
    return NULL;
  }
  if (0 != pthread_mutex_init (&ws->lock, NULL))
  {
    close (ws->wake[0]);
    close (ws->wake[1]);
    free (ws);
    return NULL;
  }
  if (0 != pthread_create (&ws->io, NULL, &io_thread, ws))
  {
    free_server (ws);
    return NULL;
  }
  return ws;
}


void
mhd_ws_server_shutdown (struct mhd_ws_server *ws)
{
  struct mhd_ws_conn *c;

  if ( (NULL == ws) || ws->joined )
    return;
  if (pthread_equal (pthread_self (), ws->io))
    return; /* misuse (called from a callback): joining ourselves would hang */
  pthread_mutex_lock (&ws->lock);
  ws->stopping = true; /* from now on, new upgrades are refused or dropped */
  ws->stop_deadline = now_ms () + ws->opt.close_timeout_ms;
  for (c = ws->head; NULL != c; c = c->next)
  {
    /* going away: drop unsent data, send 1001 next, then drop the socket */
    discard_queue_locked (c, true);
    c->hard_close = true;
    if (! c->close_written &&
        ! ((NULL != c->qhead) && (OP_CLOSE == c->qhead->frame->op)))
    {
      c->close_queued = false; /* a Close not started yet was just dropped */
      (void) enqueue_close_locked (c, MHD_WS_CLOSE_GOING_AWAY);
    }
  }
  wake_locked (ws);
  pthread_mutex_unlock (&ws->lock);
  pthread_join (ws->io, NULL); /* returns once every connection is finished */
  ws->joined = true;
}


void
mhd_ws_server_destroy (struct mhd_ws_server *ws)
{
  if (NULL == ws)
    return;
  mhd_ws_server_shutdown (ws);
  if (! ws->joined)
    return; /* misuse (called from a callback) */
  /* MHD_stop_daemon() has returned (documented requirement), so no upgrade
     handler can still run and use ws */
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
                struct MHD_Connection *connection)
{
  const char *key, *version;
  char accept[29];
  struct MHD_Response *r;
  enum MHD_Result ret;
  bool stopping;

  if ( (NULL == ws) || (NULL == connection) )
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

  pthread_mutex_lock (&ws->lock);
  stopping = ws->stopping;
  pthread_mutex_unlock (&ws->lock);
  if (stopping)
    return queue_error (connection, MHD_HTTP_SERVICE_UNAVAILABLE);

  /* nothing is allocated per request: if MHD fails to send the 101,
     on_upgraded simply never runs and there is nothing to free */
  r = MHD_create_response_for_upgrade (&on_upgraded, ws);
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
  return ret;
}


int
mhd_ws_send (struct mhd_ws_conn *conn,
             enum mhd_ws_type type,
             const void *data,
             size_t len)
{
  struct frame *f;
  int ret;

  if ( (NULL == conn) || ((NULL == data) && (len > 0)) ||
       ((MHD_WS_TEXT != type) && (MHD_WS_BINARY != type)) )
    return -1;
  f = frame_new ((int) type, data, len);
  if (NULL == f)
    return -1;
  pthread_mutex_lock (&conn->ws->lock);
  ret = enqueue_locked (conn, f);
  pthread_mutex_unlock (&conn->ws->lock);
  frame_unref (f);
  return ret;
}


int
mhd_ws_broadcast (struct mhd_ws_server *ws,
                  enum mhd_ws_type type,
                  const void *data,
                  size_t len)
{
  struct mhd_ws_conn *c;
  struct frame *f;
  int n = 0;

  if ( (NULL == ws) || ((NULL == data) && (len > 0)) ||
       ((MHD_WS_TEXT != type) && (MHD_WS_BINARY != type)) )
    return 0;
  f = frame_new ((int) type, data, len); /* built once, shared by all queues */
  if (NULL == f)
    return 0;
  pthread_mutex_lock (&ws->lock);
  for (c = ws->head; NULL != c; c = c->next)
    if (0 == enqueue_locked (c, f))
      n++;
  pthread_mutex_unlock (&ws->lock);
  frame_unref (f);
  return n;
}


int
mhd_ws_close (struct mhd_ws_conn *conn,
              uint16_t code)
{
  int ret;

  if (NULL == conn)
    return -1;
  pthread_mutex_lock (&conn->ws->lock);
  ret = enqueue_close_locked (conn, code);
  pthread_mutex_unlock (&conn->ws->lock);
  return ret;
}


size_t
mhd_ws_queued_bytes (struct mhd_ws_conn *conn)
{
  size_t n;

  if (NULL == conn)
    return 0;
  pthread_mutex_lock (&conn->ws->lock);
  n = conn->queued_bytes;
  pthread_mutex_unlock (&conn->ws->lock);
  return n;
}
