/*
 * End-to-end tests: a real MHD daemon and a raw-socket WebSocket client.
 * SPDX-License-Identifier: LGPL-2.1-only
 */
#define _GNU_SOURCE /* strcasestr */
#include <mhd_ws.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (! (c)) { failures++; \
  fprintf (stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* main server: CLOSE policy, small limits so the tests run fast */
static struct mhd_ws_server *ws;
static const struct mhd_ws_options ws_opts = {
  .max_message_size = 64 * 1024,
  .max_queue_bytes = 1024 * 1024,
  .close_timeout_ms = 500,
};
/* second server: REJECT policy, short send timeout */
static struct mhd_ws_server *ws_reject;
static const struct mhd_ws_options reject_opts = {
  .max_queue_bytes = 64 * 1024,
  .send_timeout_ms = 1000,
  .on_queue_full = MHD_WS_QUEUE_FULL_REJECT,
};
/* third server: short idle timeout */
static struct mhd_ws_server *ws_idle;
static const struct mhd_ws_options idle_opts = {
  .idle_timeout_ms = 300,
};
static uint16_t port, main_port, reject_port, idle_port, limit_port;
static struct mhd_ws_conn *last_me; /* connection that last sent "me" */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int closed_count;

#define FLOOD_MSGS 400
#define FLOOD_SIZE 65000 /* fits the 16-bit length the test client parses */
static uint8_t flood_payload[FLOOD_SIZE];
static long flood_max_us;   /* slowest mhd_ws_broadcast call during the flood */
static int huge_first, huge_second; /* results of the two sends after "huge" */


static long
now_us (void)
{
  struct timeval tv;

  gettimeofday (&tv, NULL);
  return tv.tv_sec * 1000000L + tv.tv_usec;
}


/* Per-request data, as an application would keep it in MHD's req_cls. */
#define REQ_MAGIC 0x57534f4bu
struct req_data
{
  unsigned int magic;
};
static int req_allocs, req_frees;


static bool
req_cls_ok (void *req_cls)
{
  return (NULL != req_cls) && (REQ_MAGIC == ((struct req_data *) req_cls)->magic);
}


/* MHD_OPTION_NOTIFY_COMPLETED: the application frees its req_cls here */
static void
completed (void *cls, struct MHD_Connection *c, void **req_cls,
           enum MHD_RequestTerminationCode toe)
{
  struct req_data *d = *req_cls;

  (void) cls; (void) c; (void) toe;
  if (NULL == d)
    return;
  CHECK (REQ_MAGIC == d->magic);
  d->magic = 0;
  free (d);
  *req_cls = NULL;
  pthread_mutex_lock (&lock);
  req_frees++;
  pthread_mutex_unlock (&lock);
}


/* echo; "bcast" is broadcast to everybody; "bye" makes the server close;
   "me" records the connection for the test thread */
static void
on_message (void *cls, struct mhd_ws_conn *conn, void *req_cls,
            enum mhd_ws_type type, const void *data, size_t len)
{
  (void) cls;
  CHECK (req_cls_ok (req_cls));
  if ( (2 == len) && (0 == memcmp (data, "me", 2)) )
  {
    pthread_mutex_lock (&lock);
    last_me = conn;
    pthread_mutex_unlock (&lock);
    (void) mhd_ws_send (conn, type, data, len);
  }
  else if ( (4 == len) && (0 == memcmp (data, "huge", 4)) )
  {
    /* one message above the 1 MiB cap is accepted into an empty queue,
       but nothing more may be queued behind it */
    static uint8_t big[5 * 1024 * 1024];

    huge_first = mhd_ws_send (conn, MHD_WS_BINARY, big, sizeof (big));
    huge_second = mhd_ws_send (conn, MHD_WS_TEXT, "x", 1);
  }
  else if ( (4 == len) && (0 == memcmp (data, "fill", 4)) )
  {
    static uint8_t big[3 * 1024 * 1024];

    (void) mhd_ws_send (conn, MHD_WS_BINARY, big, sizeof (big));
  }
  else if ( (5 == len) && (0 == memcmp (data, "bcast", 5)) )
    (void) mhd_ws_broadcast (ws, type, data, len);
  else if ( (3 == len) && (0 == memcmp (data, "bye", 3)) )
    (void) mhd_ws_close (conn, 4000);
  else
    (void) mhd_ws_send (conn, type, data, len);
}


static void
on_close (void *cls, struct mhd_ws_conn *conn, void *req_cls)
{
  (void) cls; (void) conn;
  /* still valid: MHD frees it (NOTIFY_COMPLETED) only after this */
  CHECK (req_cls_ok (req_cls));
  pthread_mutex_lock (&lock);
  closed_count++;
  pthread_mutex_unlock (&lock);
}


static enum MHD_Result
handler (void *cls, struct MHD_Connection *c, const char *url, const char *method,
         const char *version, const char *upload, size_t *upload_size, void **req_cls)
{
  (void) url; (void) version; (void) upload; (void) upload_size;
  if (mhd_ws_is_upgrade_request (c, method))
  {
    if (NULL == *req_cls)
    {
      struct req_data *d = malloc (sizeof (*d));

      if (NULL == d)
        return MHD_NO;
      d->magic = REQ_MAGIC;
      *req_cls = d;
      pthread_mutex_lock (&lock);
      req_allocs++;
      pthread_mutex_unlock (&lock);
    }
    return mhd_ws_upgrade (*(struct mhd_ws_server **) cls, c);
  }
  return MHD_NO;
}


/* ---------------- client side ---------------- */

static int
dial_rcvbuf (int rcvbuf)
{
  struct sockaddr_in a;
  struct timeval tv = { 10, 0 };
  int s = socket (AF_INET, SOCK_STREAM, 0);

  if (rcvbuf > 0) /* before connect, so the TCP window stays small */
    setsockopt (s, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof (rcvbuf));
  memset (&a, 0, sizeof (a));
  a.sin_family = AF_INET;
  a.sin_port = htons (port);
  a.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
  setsockopt (s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
  if (0 != connect (s, (struct sockaddr *) &a, sizeof (a)))
  {
    perror ("connect");
    exit (2);
  }
  return s;
}


static int
dial (void)
{
  return dial_rcvbuf (0);
}


static void
put (int s, const void *p, size_t n)
{
  CHECK ((ssize_t) n == send (s, p, n, 0));
}


static int
get (int s, void *buf, size_t n)
{
  uint8_t *p = buf;

  while (n > 0)
  {
    ssize_t r = recv (s, p, n, 0);

    if (r <= 0)
      return -1;
    p += r;
    n -= (size_t) r;
  }
  return 0;
}


/* Send the handshake; returns the HTTP response head. */
static void
handshake (int s, const char *version, char *resp, size_t resp_size)
{
  char req[512];
  size_t n = 0;

  snprintf (req, sizeof (req),
            "GET /chat HTTP/1.1\r\nHost: localhost\r\n"
            "Upgrade: websocket\r\nConnection: keep-alive, Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: %s\r\n\r\n", version);
  put (s, req, strlen (req));
  /* read byte by byte up to the end of the headers: frames may follow */
  while (n + 1 < resp_size && 0 == get (s, resp + n, 1))
  {
    n++;
    if ( (n >= 4) && (0 == memcmp (resp + n - 4, "\r\n\r\n", 4)) )
      break;
  }
  resp[n] = '\0';
}


static int
open_ws_rcvbuf (int rcvbuf)
{
  char resp[1024];
  int s = dial_rcvbuf (rcvbuf);

  handshake (s, "13", resp, sizeof (resp));
  CHECK (0 == strncmp (resp, "HTTP/1.1 101", 12));
  return s;
}


static int
open_ws (void)
{
  return open_ws_rcvbuf (0);
}


/* Client frame: always masked. */
static void
send_frame (int s, int fin, int op, const void *data, size_t len)
{
  uint8_t f[16 + 70000];
  const uint8_t mask[4] = { 0x12, 0x34, 0x56, 0x78 };
  size_t h = 2, i;

  f[0] = (uint8_t) ((fin ? 0x80 : 0) | op);
  if (len <= 125)
    f[1] = (uint8_t) (0x80 | len);
  else
  {
    f[1] = 0x80 | 126;
    f[2] = (uint8_t) (len >> 8);
    f[3] = (uint8_t) len;
    h = 4;
  }
  memcpy (f + h, mask, 4);
  for (i = 0; i < len; i++)
    f[h + 4 + i] = ((const uint8_t *) data)[i] ^ mask[i & 3];
  put (s, f, h + 4 + len);
}


/* Read a server frame (must be unmasked). Returns opcode or -1. */
static int
recv_frame (int s, uint8_t *buf, size_t *len)
{
  uint8_t h[2], e[8];
  size_t n;

  if (0 != get (s, h, 2))
    return -1;
  CHECK (0 == (h[1] & 0x80));
  n = h[1] & 0x7F;
  if (126 == n)
  {
    if (0 != get (s, e, 2))
      return -1;
    n = (size_t) e[0] << 8 | e[1];
  }
  CHECK (127 != n);
  if (0 != get (s, buf, n))
    return -1;
  *len = n;
  return h[0] & 0x0F;
}


static uint16_t
expect_close (int s)
{
  uint8_t buf[256];
  size_t n;
  int op = recv_frame (s, buf, &n);

  CHECK (8 == op);
  return (8 == op && n >= 2) ? (uint16_t) (buf[0] << 8 | buf[1]) : 0;
}


static int
closed_now (void)
{
  int c;

  pthread_mutex_lock (&lock);
  c = closed_count;
  pthread_mutex_unlock (&lock);
  return c;
}


#define wait_closed(expected) wait_closed_at (expected, __LINE__)

static void
wait_closed_at (int expected, int line)
{
  int i, c = 0;

  for (i = 0; i < 1000; i++)
  {
    pthread_mutex_lock (&lock);
    c = closed_count;
    pthread_mutex_unlock (&lock);
    if (c >= expected)
      break;
    usleep (10000);
  }
  if (c != expected)
    fprintf (stderr, "line %d: %d connections closed, expected %d\n",
             line, c, expected);
  CHECK (c == expected);
}


/* ---------------- tests ---------------- */

static void
test_handshake_accept_key (void)
{
  char resp[1024];
  int s = dial ();

  handshake (s, "13", resp, sizeof (resp));
  CHECK (0 == strncmp (resp, "HTTP/1.1 101", 12));
  /* the RFC 6455 section 1.3 example */
  CHECK (NULL != strstr (resp, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
  CHECK (NULL != strcasestr (resp, "Upgrade: websocket"));
  close (s);
}


static void
test_wrong_version (void)
{
  char resp[1024];
  int s = dial ();

  handshake (s, "8", resp, sizeof (resp));
  CHECK (0 == strncmp (resp, "HTTP/1.1 426", 12));
  CHECK (NULL != strstr (resp, "Sec-WebSocket-Version: 13"));
  close (s);
}


static void
test_echo_and_sizes (void)
{
  static uint8_t big[70000], back[70000];
  uint8_t buf[128];
  size_t n, i;
  int s = open_ws ();

  send_frame (s, 1, 1, "hello", 5);
  CHECK (1 == recv_frame (s, buf, &n));
  CHECK (5 == n && 0 == memcmp (buf, "hello", 5));

  send_frame (s, 1, 2, "", 0);   /* empty binary message */
  CHECK (2 == recv_frame (s, buf, &n));
  CHECK (0 == n);

  for (i = 0; i < 60000; i++)    /* 16-bit length, both directions */
    big[i] = (uint8_t) i;
  send_frame (s, 1, 2, big, 60000);
  CHECK (2 == recv_frame (s, back, &n));
  CHECK (60000 == n && 0 == memcmp (big, back, n));

  send_frame (s, 1, 8, "\x03\xe8", 2);   /* client closes with 1000 */
  CHECK (1000 == expect_close (s));
  close (s);
}


static void
test_fragments_with_ping (void)
{
  uint8_t buf[128];
  size_t n;
  int s = open_ws ();

  send_frame (s, 0, 1, "frag", 4);
  send_frame (s, 1, 9, "pp", 2);        /* ping between fragments */
  send_frame (s, 0, 0, "men", 3);
  send_frame (s, 1, 0, "ted", 3);
  CHECK (10 == recv_frame (s, buf, &n)); /* pong first, same payload */
  CHECK (2 == n && 0 == memcmp (buf, "pp", 2));
  CHECK (1 == recv_frame (s, buf, &n));
  CHECK (10 == n && 0 == memcmp (buf, "fragmented", 10));
  close (s);
}


static void
test_protocol_errors (void)
{
  uint8_t unmasked[] = { 0x81, 0x02, 'h', 'i' };
  int s;

  s = open_ws ();               /* invalid UTF-8 (overlong '/') */
  send_frame (s, 1, 1, "\xc0\xaf", 2);
  CHECK (1007 == expect_close (s));
  close (s);

  s = open_ws ();               /* client frames must be masked */
  put (s, unmasked, sizeof (unmasked));
  CHECK (1002 == expect_close (s));
  close (s);

  s = open_ws ();               /* continuation without a start */
  send_frame (s, 1, 0, "x", 1);
  CHECK (1002 == expect_close (s));
  close (s);

  s = open_ws ();               /* reserved opcode */
  send_frame (s, 1, 3, "x", 1);
  CHECK (1002 == expect_close (s));
  close (s);

  s = open_ws ();               /* above max_message_size (64 KiB here) */
  {
    static uint8_t p[60000];

    send_frame (s, 0, 2, p, sizeof (p));
    send_frame (s, 1, 0, p, sizeof (p));
  }
  CHECK (1009 == expect_close (s));
  close (s);
}


static void
test_server_close_and_broadcast (void)
{
  uint8_t buf[128];
  size_t n;
  int a = open_ws (), b = open_ws ();

  /* MHD sends the 101 before the upgrade handler runs: an echo proves b is
     registered, otherwise it can miss the broadcast */
  send_frame (b, 1, 1, "x", 1);
  CHECK (1 == recv_frame (b, buf, &n));
  send_frame (a, 1, 1, "bcast", 5);
  CHECK (1 == recv_frame (a, buf, &n) && 5 == n);
  CHECK (1 == recv_frame (b, buf, &n) && 5 == n);

  send_frame (a, 1, 1, "bye", 3);       /* server-initiated close */
  CHECK (4000 == expect_close (a));
  send_frame (a, 1, 8, "\x0f\xa0", 2);  /* answer it */
  close (a);
  close (b);
}


/* Send "me" and return the server-side connection of @a s. */
static struct mhd_ws_conn *
whoami (int s)
{
  uint8_t buf[16];
  size_t n;
  struct mhd_ws_conn *c;

  send_frame (s, 1, 1, "me", 2);
  CHECK (1 == recv_frame (s, buf, &n));
  pthread_mutex_lock (&lock);
  c = last_me;
  pthread_mutex_unlock (&lock);
  return c;
}


/* Reads the whole flood on another thread, like a healthy client would. */
static void *
fast_reader (void *arg)
{
  static uint8_t buf[FLOOD_SIZE];
  int s = *(int *) arg, got = 0;
  size_t n;

  while (got < FLOOD_MSGS && 2 == recv_frame (s, buf, &n) && FLOOD_SIZE == n)
    got++;
  *(int *) arg = got;
  return NULL;
}


static void
test_slow_client_is_dropped (void)
{
  uint8_t buf[16];
  size_t n;
  pthread_t t;
  int slow = open_ws_rcvbuf (4096), fast = open_ws ();
  int fast_arg = fast, before = closed_now ();
  struct mhd_ws_conn *fast_conn;
  int i;

  /* make sure both are registered before the flood */
  send_frame (slow, 1, 1, "x", 1);
  CHECK (1 == recv_frame (slow, buf, &n));
  fast_conn = whoami (fast);

  /* the application produces from its own thread (callbacks run on the
     library's I/O thread and must not block it); slow never reads again.
     Backpressure: the producer paces itself on the healthy client's queue,
     so only the stalled client reaches the cap. */
  pthread_create (&t, NULL, &fast_reader, &fast_arg);
  for (i = 0; i < FLOOD_MSGS; i++)
  {
    long t0 = now_us (), dt;
    int spins = 0;

    (void) mhd_ws_broadcast (ws, MHD_WS_BINARY, flood_payload, FLOOD_SIZE);
    dt = now_us () - t0;
    if (dt > flood_max_us)
      flood_max_us = dt;
    while ( (mhd_ws_queued_bytes (fast_conn) > ws_opts.max_queue_bytes / 2) &&
            (spins++ < 50000) )
      usleep (100);
  }
  pthread_join (t, NULL);

  CHECK (FLOOD_MSGS == fast_arg);       /* the healthy client got everything */
  wait_closed (before + 1);             /* the slow one was dropped */
  CHECK (flood_max_us < 200000);        /* and broadcast never waited for it */
  close (slow);

  send_frame (fast, 1, 8, "\x03\xe8", 2);
  CHECK (1000 == expect_close (fast));
  close (fast);
  wait_closed (before + 2);
}


static void
test_queue_cap_after_big_message (void)
{
  int s = open_ws_rcvbuf (4096), before = closed_now ();

  send_frame (s, 1, 1, "huge", 4);
  wait_closed (before + 1);
  CHECK (0 == huge_first);
  CHECK (-1 == huge_second);
  close (s);
}


static void
test_close_timeout (void)
{
  uint8_t buf[16];
  int s = open_ws (), before = closed_now ();
  long t0;

  send_frame (s, 1, 1, "bye", 3);
  CHECK (4000 == expect_close (s));     /* ... and never answer it */
  t0 = now_us ();
  wait_closed (before + 1);
  CHECK (now_us () - t0 >= 300000);     /* waited ~close_timeout_ms (500 ms) */
  CHECK (now_us () - t0 < 3000000);
  CHECK (0 >= recv (s, buf, sizeof (buf), 0)); /* then dropped the socket */
  close (s);
}


/* Idle: a silent client gets a Ping, then is dropped; one that answers stays. */
static void
test_idle_timeout (void)
{
  uint8_t buf[16];
  size_t n;
  int s, before = closed_now ();
  long t0;

  port = idle_port;
  /* silent: Ping after ~300 ms, dropped ~300 ms later */
  s = open_ws ();
  t0 = now_us ();
  CHECK (9 == recv_frame (s, buf, &n));
  CHECK (now_us () - t0 >= 200000);
  wait_closed (before + 1);
  CHECK (now_us () - t0 < 2000000);
  CHECK (0 >= recv (s, buf, sizeof (buf), 0));
  close (s);

  /* answers each Ping: still open after several idle periods */
  s = open_ws ();
  t0 = now_us ();
  while (now_us () - t0 < 1200000)
  {
    if (9 != recv_frame (s, buf, &n))
      break;
    send_frame (s, 1, 0xA, buf, n);
  }
  CHECK (now_us () - t0 >= 1200000);
  CHECK (closed_now () == before + 1);
  send_frame (s, 1, 1, "x", 1); /* and it still echoes */
  CHECK (1 == recv_frame (s, buf, &n));
  send_frame (s, 1, 8, "\x03\xE8", 2);
  CHECK (1000 == expect_close (s));
  close (s);
  wait_closed (before + 2);
  port = main_port;
}


/* MHD_OPTION_CONNECTION_LIMIT counts open WebSockets until they close: a
   client over the limit is not served until one closes. (libmicrohttpd then
   either leaves it in the listen queue, served once a slot frees, as with
   epoll on Linux, or accepts and closes it at once, as with poll on macOS.) */
static void
test_connection_limit (void)
{
  char resp[1024];
  struct timeval short_wait = { 0, 500000 }, long_wait = { 10, 0 };
  size_t n = 0;
  int s1, s2, s3, s4, before = closed_now ();

  port = limit_port; /* a daemon with a limit of 2 */
  s1 = open_ws ();
  s2 = open_ws ();
  s3 = dial_rcvbuf (0);
  setsockopt (s3, SOL_SOCKET, SO_RCVTIMEO, &short_wait, sizeof (short_wait));
  handshake (s3, "13", resp, sizeof (resp));
  CHECK (0 != strncmp (resp, "HTTP/1.1 101", 12)); /* not served: 2 are open */
  send_frame (s1, 1, 8, "\x03\xE8", 2);
  CHECK (1000 == expect_close (s1));
  close (s1);
  wait_closed (before + 1);
  /* a slot is free: the waiting client gets it, or a new one does */
  setsockopt (s3, SOL_SOCKET, SO_RCVTIMEO, &long_wait, sizeof (long_wait));
  while ( (n + 1 < sizeof (resp)) && (0 == get (s3, resp + n, 1)) )
  {
    n++;
    if ( (n >= 4) && (0 == memcmp (resp + n - 4, "\r\n\r\n", 4)) )
      break;
  }
  if ( (n >= 12) && (0 == strncmp (resp, "HTTP/1.1 101", 12)) )
    s4 = s3;
  else
  {
    close (s3);
    s4 = open_ws ();
  }
  send_frame (s4, 1, 1, "ok", 2);
  CHECK (1 == recv_frame (s4, (uint8_t *) resp, &n));
  close (s2);
  close (s4);
  wait_closed (before + 3);
  port = main_port;
}


/* REJECT policy: a full queue fails the send but keeps the connection. */
static void
test_reject_keeps_connection (void)
{
  static uint8_t chunk[16384];
  uint8_t buf[sizeof (chunk)];
  size_t n;
  int s, i, queued = 0, rc = 0, got = 0;
  struct mhd_ws_conn *c;

  port = reject_port;
  s = open_ws_rcvbuf (4096);
  c = whoami (s);
  for (i = 0; i < 100000; i++)
  {
    rc = mhd_ws_send (c, MHD_WS_BINARY, chunk, sizeof (chunk));
    if (0 != rc)
      break;
    queued++;
  }
  CHECK (-1 == rc);
  CHECK (queued > 0);
  /* still open: every accepted message arrives, then a normal echo */
  for (i = 0; i < queued; i++)
    if ( (2 == recv_frame (s, buf, &n)) && (sizeof (chunk) == n) )
      got++;
  CHECK (got == queued);
  send_frame (s, 1, 1, "x", 1);
  CHECK (1 == recv_frame (s, buf, &n) && 1 == n);
  CHECK (0 == mhd_ws_queued_bytes (c)); /* everything was written */

  /* send timeout: fill again and stop reading; dropped after ~1 s */
  {
    int before = closed_now ();
    long t0;

    int k;

    /* the kernel's socket buffers hold more than the 64 KiB queue: keep
       filling until data stays queued, i.e. writes really stall */
    for (k = 0; k < 2000; k++)
    {
      while (0 == mhd_ws_send (c, MHD_WS_BINARY, chunk, sizeof (chunk)))
        ;
      usleep (20000);
      if (mhd_ws_queued_bytes (c) > 0)
        break;
    }
    CHECK (mhd_ws_queued_bytes (c) > 0);
    t0 = now_us ();
    wait_closed (before + 1);
    CHECK (now_us () - t0 >= 700000);
    CHECK (now_us () - t0 < 5000000);
  }
  close (s);
  port = main_port;
}


/* Clients that send the handshake and vanish at once: whether or not the 101
   got out, every req_cls must be freed (and, under LeakSanitizer, the library
   must not leak anything). */
static void
test_abandoned_handshakes (void)
{
  const char *req =
    "GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
    "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Sec-WebSocket-Version: 13\r\n\r\n";
  struct linger rst = { 1, 0 };
  int i, allocs = 0, frees = 0;

  for (i = 0; i < 50; i++)
  {
    int s = dial ();

    setsockopt (s, SOL_SOCKET, SO_LINGER, &rst, sizeof (rst)); /* close = RST */
    put (s, req, strlen (req));
    if (0 != (i & 1))
      usleep (1000);
    close (s);
  }
  for (i = 0; i < 500; i++)
  {
    pthread_mutex_lock (&lock);
    allocs = req_allocs;
    frees = req_frees;
    pthread_mutex_unlock (&lock);
    if (allocs == frees)
      break;
    usleep (10000);
  }
  CHECK (allocs == frees);
}


static void
test_destroy_closes_open_connections (struct MHD_Daemon *d)
{
  uint8_t buf[16];
  size_t n;
  int s = open_ws ();
  int stuck = open_ws_rcvbuf (4096);
  int before;
  long t0;

  /* MHD sends the 101 before the upgrade handler runs: an echo proves the
     connection is registered, so destroy must close it (with on_close) */
  send_frame (s, 1, 1, "ping", 4);
  CHECK (1 == recv_frame (s, buf, &n));
  /* "stuck" never reads a 3 MiB message: its writer blocks in send() */
  send_frame (stuck, 1, 1, "x", 1);
  CHECK (1 == recv_frame (stuck, buf, &n));
  send_frame (stuck, 1, 1, "fill", 4);
  usleep (200000);
  before = closed_now ();
  t0 = now_us ();
  mhd_ws_server_shutdown (ws);          /* bounded: ~close_timeout_ms, not 30 s */
  CHECK (now_us () - t0 < 3000000);
  CHECK (1001 == expect_close (s));
  CHECK (closed_now () == before + 2);
  close (s);
  close (stuck);
  /* after shutdown, a new handshake is refused */
  {
    char resp[1024];
    int late = dial ();

    handshake (late, "13", resp, sizeof (resp));
    CHECK (0 == strncmp (resp, "HTTP/1.1 503", 12));
    close (late);
  }
  MHD_stop_daemon (d);
  mhd_ws_server_destroy (ws);           /* after MHD_stop_daemon */
  ws = NULL;
}


int
main (void)
{
  struct MHD_Daemon *d, *d_reject, *d_idle, *d_limit;
  const struct mhd_ws_options bad = { .on_queue_full = 42 };
  int expected_closed;
  const unsigned int flags = MHD_ALLOW_UPGRADE | MHD_USE_AUTO
                             | MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_ERROR_LOG;

  /* invalid arguments are refused */
  CHECK (NULL == mhd_ws_server_create (&on_message, NULL, NULL, &bad));
  CHECK (NULL == mhd_ws_server_create (NULL, NULL, NULL, NULL));
  ws = mhd_ws_server_create (&on_message, &on_close, NULL, &ws_opts);
  ws_reject = mhd_ws_server_create (&on_message, &on_close, NULL, &reject_opts);
  ws_idle = mhd_ws_server_create (&on_message, &on_close, NULL, &idle_opts);
  d = MHD_start_daemon (flags, 0, NULL, NULL, &handler, &ws,
                        MHD_OPTION_NOTIFY_COMPLETED, &completed, NULL,
                        MHD_OPTION_END);
  d_reject = MHD_start_daemon (flags, 0, NULL, NULL, &handler, &ws_reject,
                               MHD_OPTION_NOTIFY_COMPLETED, &completed, NULL,
                               MHD_OPTION_END);
  d_limit = MHD_start_daemon (flags, 0, NULL, NULL, &handler, &ws_reject,
                              MHD_OPTION_NOTIFY_COMPLETED, &completed, NULL,
                              MHD_OPTION_CONNECTION_LIMIT, 2u,
                              MHD_OPTION_END);
  d_idle = MHD_start_daemon (flags, 0, NULL, NULL, &handler, &ws_idle,
                             MHD_OPTION_NOTIFY_COMPLETED, &completed, NULL,
                             MHD_OPTION_END);
  if ( (NULL == ws) || (NULL == ws_reject) || (NULL == d) || (NULL == d_reject) ||
       (NULL == ws_idle) || (NULL == d_idle) || (NULL == d_limit) )
  {
    fprintf (stderr, "setup failed\n");
    return 2;
  }
  main_port = MHD_get_daemon_info (d, MHD_DAEMON_INFO_BIND_PORT)->port;
  reject_port = MHD_get_daemon_info (d_reject, MHD_DAEMON_INFO_BIND_PORT)->port;
  idle_port = MHD_get_daemon_info (d_idle, MHD_DAEMON_INFO_BIND_PORT)->port;
  limit_port = MHD_get_daemon_info (d_limit, MHD_DAEMON_INFO_BIND_PORT)->port;
  port = main_port;

  test_handshake_accept_key ();
  test_wrong_version ();
  test_echo_and_sizes ();
  test_fragments_with_ping ();
  test_protocol_errors ();
  test_server_close_and_broadcast ();
  /* every upgraded connection so far must have reported its close:
     accept-key, echo, fragments, 5 protocol errors, 2 broadcast */
  expected_closed = 1 + 1 + 1 + 5 + 2;
  wait_closed (expected_closed);
  test_slow_client_is_dropped ();
  test_queue_cap_after_big_message ();
  test_close_timeout ();
  test_reject_keeps_connection ();
  test_idle_timeout ();
  test_connection_limit ();
  test_abandoned_handshakes ();
  test_destroy_closes_open_connections (d);
  mhd_ws_server_shutdown (ws_reject);
  MHD_stop_daemon (d_reject);
  MHD_stop_daemon (d_limit);
  mhd_ws_server_destroy (ws_reject);
  mhd_ws_server_shutdown (ws_idle);
  MHD_stop_daemon (d_idle);
  mhd_ws_server_destroy (ws_idle);
  /* every per-request req_cls was handed back to the application */
  CHECK (req_allocs > 0);
  CHECK (req_allocs == req_frees);

  if (0 == failures)
    printf ("all tests passed\n");
  return (0 == failures) ? 0 : 1;
}
