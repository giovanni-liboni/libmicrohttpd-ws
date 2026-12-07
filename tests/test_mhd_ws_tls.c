/*
 * End-to-end tests over HTTPS (wss://): a TLS MHD daemon and a GnuTLS client.
 * With TLS, MHD hands the upgrade handler one end of a socketpair and relays
 * between it and the TLS connection; these tests check that the library works
 * unchanged through that relay, including backpressure and shutdown.
 *   test_mhd_ws_tls TLS_DIR     (TLS_DIR holds cert.pem and key.pem)
 * SPDX-License-Identifier: LGPL-2.1-only
 */
#include <mhd_ws.h>

#include <arpa/inet.h>
#include <gnutls/gnutls.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (! (c)) { failures++; \
  fprintf (stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static struct mhd_ws_server *ws;
static const struct mhd_ws_options ws_opts = {
  .max_queue_bytes = 256 * 1024,
  .close_timeout_ms = 3000, /* long, so a close that waits for it is caught */
  .max_message_size = 1024 * 1024,
};
static uint16_t port;
static gnutls_certificate_credentials_t xcred;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int closed_count;
static struct mhd_ws_conn *flood_conn; /* connection that sent "flood" */
static int flood_closed;


static long
now_us (void)
{
  struct timeval tv;

  gettimeofday (&tv, NULL);
  return tv.tv_sec * 1000000L + tv.tv_usec;
}


static char *
read_file (const char *dir, const char *name)
{
  char path[4096];
  FILE *f;
  char *buf;
  long n;

  snprintf (path, sizeof (path), "%s/%s", dir, name);
  f = fopen (path, "rb");
  if (NULL == f)
    return NULL;
  fseek (f, 0, SEEK_END);
  n = ftell (f);
  fseek (f, 0, SEEK_SET);
  buf = malloc ((size_t) n + 1);
  if ( (NULL != buf) && ((size_t) n == fread (buf, 1, (size_t) n, f)) )
    buf[n] = '\0';
  fclose (f);
  return buf;
}


/* echo, except "flood": remember the connection for the backpressure test */
static void
on_message (void *cls, struct mhd_ws_conn *conn, void *req_cls,
            enum mhd_ws_type type, const void *data, size_t len)
{
  (void) cls; (void) req_cls;
  if ( (MHD_WS_TEXT == type) && (5 == len) && (0 == memcmp (data, "flood", 5)) )
  {
    pthread_mutex_lock (&lock);
    flood_conn = conn;
    pthread_mutex_unlock (&lock);
    return;
  }
  (void) mhd_ws_send (conn, type, data, len);
}


static void
on_close (void *cls, struct mhd_ws_conn *conn, void *req_cls)
{
  (void) cls; (void) req_cls;
  /* the flood loop holds the lock while it uses flood_conn */
  pthread_mutex_lock (&lock);
  closed_count++;
  if (conn == flood_conn)
  {
    flood_conn = NULL;
    flood_closed = 1;
  }
  pthread_mutex_unlock (&lock);
}


static enum MHD_Result
handler (void *cls, struct MHD_Connection *c, const char *url, const char *method,
         const char *version, const char *upload, size_t *upload_size,
         void **req_cls)
{
  (void) cls; (void) url; (void) version; (void) upload; (void) upload_size;
  (void) req_cls;
  if (mhd_ws_is_upgrade_request (c, method))
    return mhd_ws_upgrade (ws, c);
  return MHD_NO;
}


/* ---------- TLS client ---------- */

struct client
{
  int fd;
  gnutls_session_t s;
};


/* Connect and finish the TLS handshake, verifying the certificate. */
static int
tls_dial (struct client *c)
{
  struct sockaddr_in a = { 0 };
  int r;

  a.sin_family = AF_INET;
  a.sin_port = htons (port);
  a.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
  c->fd = socket (AF_INET, SOCK_STREAM, 0);
  if ( (c->fd < 0) || (0 != connect (c->fd, (struct sockaddr *) &a, sizeof (a))) )
    return -1;
  gnutls_init (&c->s, GNUTLS_CLIENT);
  gnutls_set_default_priority (c->s);
  gnutls_credentials_set (c->s, GNUTLS_CRD_CERTIFICATE, xcred);
  gnutls_server_name_set (c->s, GNUTLS_NAME_DNS, "localhost", 9);
  gnutls_session_set_verify_cert (c->s, "localhost", 0);
  gnutls_transport_set_int (c->s, c->fd);
  gnutls_record_set_timeout (c->s, 5000);
  gnutls_handshake_set_timeout (c->s, 5000);
  do
    r = gnutls_handshake (c->s);
  while ( (r < 0) && (0 == gnutls_error_is_fatal (r)) );
  if (r < 0)
    fprintf (stderr, "TLS handshake: %s\n", gnutls_strerror (r));
  return (r < 0) ? -1 : 0;
}


static void
tls_close (struct client *c)
{
  gnutls_deinit (c->s);
  close (c->fd);
}


/* Write all of p; 0 on success, -1 on error (e.g. the server reset us). */
static int
put (struct client *c, const void *p, size_t n)
{
  const uint8_t *b = p;

  while (n > 0)
  {
    ssize_t w = gnutls_record_send (c->s, b, n);

    if (GNUTLS_E_AGAIN == w || GNUTLS_E_INTERRUPTED == w)
      continue;
    if (w <= 0)
      return -1;
    b += w;
    n -= (size_t) w;
  }
  return 0;
}


/* Read exactly n bytes; 0 on success, -1 on EOF, error or timeout. */
static int
get (struct client *c, void *buf, size_t n)
{
  uint8_t *b = buf;

  while (n > 0)
  {
    ssize_t r = gnutls_record_recv (c->s, b, n);

    if (GNUTLS_E_INTERRUPTED == r)
      continue;
    if (r <= 0)
      return -1;
    b += r;
    n -= (size_t) r;
  }
  return 0;
}


/* TLS, then the WebSocket handshake; returns 0 when the 101 arrived. */
static int
open_wss (struct client *c)
{
  const char *req =
    "GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
    "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Sec-WebSocket-Version: 13\r\n\r\n";
  char resp[1024];
  size_t n = 0;

  if (0 != tls_dial (c))
    return -1;
  put (c, req, strlen (req));
  while (n + 1 < sizeof (resp))
  {
    if (0 != get (c, resp + n, 1))
      return -1;
    n++;
    resp[n] = '\0';
    if ( (n >= 4) && (0 == memcmp (resp + n - 4, "\r\n\r\n", 4)) )
      break;
  }
  if ( (0 != strncmp (resp, "HTTP/1.1 101", 12)) ||
       (NULL == strstr (resp, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")) )
    return -1;
  return 0;
}


static int
send_frame (struct client *c, int op, const void *data, size_t len)
{
  uint8_t h[14], mask[4] = { 0x12, 0x34, 0x56, 0x78 };
  uint8_t *p = malloc (len + 1);
  size_t hl = 2, i;
  int ret;

  h[0] = (uint8_t) (0x80 | op);
  if (len < 126)
    h[1] = (uint8_t) (0x80 | len);
  else if (len <= 0xFFFF)
  {
    h[1] = 0x80 | 126;
    h[2] = (uint8_t) (len >> 8);
    h[3] = (uint8_t) len;
    hl = 4;
  }
  else
  {
    h[1] = 0x80 | 127;
    for (i = 0; i < 8; i++)
      h[2 + i] = (uint8_t) ((uint64_t) len >> (56 - 8 * i));
    hl = 10;
  }
  memcpy (h + hl, mask, 4);
  hl += 4;
  for (i = 0; i < len; i++)
    p[i] = ((const uint8_t *) data)[i] ^ mask[i % 4];
  ret = ( (0 == put (c, h, hl)) && (0 == put (c, p, len)) ) ? 0 : -1;
  free (p);
  return ret;
}


/* Returns the opcode (-1 on error); *data is malloc'd, caller frees. */
static int
recv_frame (struct client *c, uint8_t **data, size_t *len)
{
  uint8_t h[8];
  uint64_t n;
  int i, op;

  *data = NULL;
  if (0 != get (c, h, 2))
    return -1;
  op = h[0] & 0x0F; /* h is reused for the extended length */
  n = h[1] & 0x7F;
  if (126 == n)
  {
    if (0 != get (c, h, 2))
      return -1;
    n = ((uint64_t) h[0] << 8) | h[1];
  }
  else if (127 == n)
  {
    if (0 != get (c, h, 8))
      return -1;
    for (n = 0, i = 0; i < 8; i++)
      n = (n << 8) | h[i];
  }
  *data = malloc ((size_t) n + 1);
  if ( (NULL == *data) || (0 != get (c, *data, (size_t) n)) )
    return -1;
  *len = (size_t) n;
  return op;
}


/* Expect a Close frame; returns its status code, or -1. */
static int
expect_close (struct client *c)
{
  uint8_t *d;
  size_t n;
  int op = recv_frame (c, &d, &n);
  int code = ( (0x8 == op) && (n >= 2) ) ? ((d[0] << 8) | d[1]) : -1;

  free (d);
  return code;
}


/* After the closing handshake: the server must end the connection itself
   (RFC 6455 7.1.1) instead of waiting for us until close_timeout_ms. */
static int
expect_eof_within_ms (struct client *c, long ms)
{
  uint8_t b;
  long t0 = now_us ();
  ssize_t r;

  do
    r = gnutls_record_recv (c->s, &b, 1);
  while (GNUTLS_E_INTERRUPTED == r || GNUTLS_E_AGAIN == r);
  /* 0 = close_notify; a bare TCP close is also an end */
  return ( (0 == r) || (GNUTLS_E_PREMATURE_TERMINATION == r) ) &&
         (now_us () - t0 < ms * 1000);
}


static int
closed_now (void)
{
  int n;

  pthread_mutex_lock (&lock);
  n = closed_count;
  pthread_mutex_unlock (&lock);
  return n;
}


static int
wait_closed (int expected)
{
  int i;

  for (i = 0; i < 500 && closed_now () < expected; i++)
    usleep (10000);
  return closed_now () >= expected;
}


/* ---------- tests ---------- */

static void
test_echo (void)
{
  struct client c;
  static uint8_t big[300 * 1000]; /* > 64 KiB: 64-bit length, many TLS records */
  uint8_t *d;
  size_t n, i;
  int before = closed_now ();

  CHECK (0 == open_wss (&c));
  send_frame (&c, 0x1, "hello wss", 9);
  CHECK (0x1 == recv_frame (&c, &d, &n));
  CHECK ( (9 == n) && (0 == memcmp (d, "hello wss", 9)) );
  free (d);

  for (i = 0; i < sizeof (big); i++)
    big[i] = (uint8_t) (i * 7);
  send_frame (&c, 0x2, big, sizeof (big));
  CHECK (0x2 == recv_frame (&c, &d, &n));
  CHECK ( (sizeof (big) == n) && (0 == memcmp (d, big, n)) );
  free (d);

  send_frame (&c, 0x9, "pp", 2);
  CHECK (0xA == recv_frame (&c, &d, &n)); /* pong with the same payload */
  CHECK ( (2 == n) && (0 == memcmp (d, "pp", 2)) );
  free (d);

  /* client-initiated close: the server answers with the same code */
  send_frame (&c, 0x8, "\x03\xE8", 2);
  CHECK (1000 == expect_close (&c));
  CHECK (expect_eof_within_ms (&c, 1000));
  CHECK (wait_closed (before + 1));
  tls_close (&c);
}


/* A message over max_message_size, still being uploaded when the server
   answers 1009: the server must read past it and wait for our Close. Closing
   with the rest unread would reset the TLS connection (no lingering close
   through MHD's relay), and the client could lose the 1009. */
static void
test_too_big_closes_cleanly (void)
{
  struct client c;
  size_t n = 4 * ws_opts.max_message_size;
  uint8_t *big = calloc (1, n);
  int before = closed_now ();

  CHECK (0 == open_wss (&c));
  CHECK (0 == send_frame (&c, 0x2, big, n)); /* fails if the server resets us */
  CHECK (0 == send_frame (&c, 0x8, "\x03\xF1", 2)); /* our answer to the 1009 */
  CHECK (1009 == expect_close (&c));
  CHECK (expect_eof_within_ms (&c, 1000));
  CHECK (wait_closed (before + 1));
  tls_close (&c);
  free (big);
}


/* A client that stops reading: backpressure has to cross MHD's TLS relay
   (socketpair -> MHD buffer -> TLS socket) for the queue cap to trigger. */
static void
test_stalled_client_is_dropped (void)
{
  struct client c;
  static uint8_t chunk[64 * 1024];
  long sent = 0, t0;
  int i, r = 0, rcvbuf = 4096;

  CHECK (0 == open_wss (&c));
  setsockopt (c.fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof (rcvbuf));
  send_frame (&c, 0x1, "flood", 5);
  for (i = 0; i < 500; i++)
  {
    pthread_mutex_lock (&lock);
    r = (NULL != flood_conn);
    pthread_mutex_unlock (&lock);
    if (r)
      break;
    usleep (10000);
  }
  CHECK (r);
  /* the client never reads; at most 256 MiB, far beyond any buffering */
  for (i = 0; i < 4096; i++)
  {
    pthread_mutex_lock (&lock);
    r = flood_closed ? -1 : mhd_ws_send (flood_conn, MHD_WS_BINARY, chunk,
                                         sizeof (chunk));
    pthread_mutex_unlock (&lock);
    if (0 != r)
      break;
    sent += (long) sizeof (chunk);
  }
  CHECK (-1 == r); /* the cap was hit: backpressure got through the relay */
  t0 = now_us ();
  for (i = 0, r = 0; i < 500 && ! r; i++)
  {
    pthread_mutex_lock (&lock);
    r = flood_closed;
    pthread_mutex_unlock (&lock);
    if (! r)
      usleep (10000);
  }
  CHECK (r);
  CHECK (now_us () - t0 < 5000000);
  printf ("stalled client dropped after %ld KiB queued\n", sent / 1024);
  tls_close (&c);
}


static void
test_shutdown_sends_going_away (struct MHD_Daemon *d)
{
  struct client c;
  uint8_t *p;
  size_t n;
  long t0;

  CHECK (0 == open_wss (&c));
  /* an echo proves the connection is registered (101 precedes the handler) */
  send_frame (&c, 0x1, "x", 1);
  CHECK (0x1 == recv_frame (&c, &p, &n));
  free (p);
  t0 = now_us ();
  mhd_ws_server_shutdown (ws);
  CHECK (now_us () - t0 < 3000000);
  CHECK (1001 == expect_close (&c));
  tls_close (&c);
  MHD_stop_daemon (d);
  mhd_ws_server_destroy (ws);
}


int
main (int argc, char **argv)
{
  struct MHD_Daemon *d;
  char *cert, *key, path[4096];

  if (2 != argc)
  {
    fprintf (stderr, "usage: %s TLS_DIR\n", argv[0]);
    return 2;
  }
  cert = read_file (argv[1], "cert.pem");
  key = read_file (argv[1], "key.pem");
  if ( (NULL == cert) || (NULL == key) )
  {
    fprintf (stderr, "cannot read cert.pem / key.pem in %s\n", argv[1]);
    return 2;
  }
  signal (SIGPIPE, SIG_IGN); /* a reset connection must fail a CHECK, not kill us */
  gnutls_global_init ();
  gnutls_certificate_allocate_credentials (&xcred);
  snprintf (path, sizeof (path), "%s/cert.pem", argv[1]);
  /* the self-signed test certificate is its own trust anchor */
  CHECK (1 == gnutls_certificate_set_x509_trust_file (xcred, path,
                                                      GNUTLS_X509_FMT_PEM));

  ws = mhd_ws_server_create (&on_message, &on_close, NULL, &ws_opts);
  d = MHD_start_daemon (MHD_USE_TLS | MHD_ALLOW_UPGRADE | MHD_USE_AUTO
                        | MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_ERROR_LOG,
                        0, NULL, NULL, &handler, NULL,
                        MHD_OPTION_HTTPS_MEM_CERT, cert,
                        MHD_OPTION_HTTPS_MEM_KEY, key,
                        MHD_OPTION_END);
  if ( (NULL == ws) || (NULL == d) )
  {
    fprintf (stderr, "cannot start the TLS daemon\n");
    return 1;
  }
  port = MHD_get_daemon_info (d, MHD_DAEMON_INFO_BIND_PORT)->port;

  test_echo ();
  test_too_big_closes_cleanly ();
  test_stalled_client_is_dropped ();
  test_shutdown_sends_going_away (d);

  gnutls_certificate_free_credentials (xcred);
  gnutls_global_deinit ();
  free (cert);
  free (key);
  if (0 == failures)
    printf ("all tests passed\n");
  return (0 == failures) ? 0 : 1;
}
