/*
 * Load client: N WebSocket connections to an echo server, each doing M
 * round trips of an S-byte binary message, all at once (one poll() loop).
 * Every echo is checked byte for byte; each connection ends with a Close.
 *   load HOST PORT CONNECTIONS MESSAGES SIZE      (SIZE <= 65535)
 * Prints connections opened, round trips, elapsed time and rates; exits 1 on
 * any error. SPDX-License-Identifier: LGPL-2.1-only
 */
#define _GNU_SOURCE /* memmem */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum state { HANDSHAKE, RUNNING, CLOSING, DONE };

struct conn
{
  int fd;
  enum state st;
  int sent, echoed;
  uint8_t *out; size_t out_len, out_off;   /* bytes to write */
  uint8_t *in; size_t in_len;              /* bytes read, not parsed yet */
};

static size_t size, in_cap;
static int messages;
static uint8_t *payload;


static double
now_s (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}


static void
fail (const char *what, int i)
{
  fprintf (stderr, "connection %d: %s (%s)\n", i, what, strerror (errno));
  exit (1);
}


/* Queue one masked client frame (the mask is fixed: fine for a test). */
static void
queue_frame (struct conn *c, int op, const uint8_t *data, size_t len)
{
  static const uint8_t mask[4] = { 0x37, 0xfa, 0x21, 0x3d };
  size_t h = (len < 126) ? 2 : 4, i;

  c->out_len = h + 4 + len;
  c->out_off = 0;
  c->out[0] = (uint8_t) (0x80 | op);
  if (len < 126)
    c->out[1] = (uint8_t) (0x80 | len);
  else
  {
    c->out[1] = 0x80 | 126;
    c->out[2] = (uint8_t) (len >> 8);
    c->out[3] = (uint8_t) len;
  }
  memcpy (c->out + h, mask, 4);
  for (i = 0; i < len; i++)
    c->out[h + 4 + i] = data[i] ^ mask[i & 3];
}


/* Parse what is buffered. @return -1 on a protocol error */
static int
parse (struct conn *c)
{
  for (;;)
  {
    size_t h, n;
    int op;

    if (HANDSHAKE == c->st)
    {
      uint8_t *end = memmem (c->in, c->in_len, "\r\n\r\n", 4);

      if (NULL == end)
        return 0;
      if (0 != memcmp (c->in, "HTTP/1.1 101", 12))
        return -1;
      h = (size_t) (end + 4 - c->in);
      memmove (c->in, c->in + h, c->in_len - h);
      c->in_len -= h;
      c->st = RUNNING;
      queue_frame (c, 2, payload, size);
      c->sent = 1;
      continue;
    }
    if (c->in_len < 2)
      return 0;
    op = c->in[0] & 0x0F;
    n = c->in[1] & 0x7F;
    h = 2;
    if (126 == n)
    {
      if (c->in_len < 4)
        return 0;
      n = (size_t) c->in[2] << 8 | c->in[3];
      h = 4;
    }
    else if (127 == n)
      return -1;
    if (c->in_len < h + n)
      return 0;
    if (0x9 == op)
      ; /* a server Ping (idle timeout): we are busy, not idle */
    else if ( (RUNNING == c->st) && (2 == op) && (n == size) &&
              (0 == memcmp (c->in + h, payload, n)) )
    {
      c->echoed++;
      if (c->sent < messages)
      {
        queue_frame (c, 2, payload, size);
        c->sent++;
      }
      else
      {
        queue_frame (c, 8, (const uint8_t *) "\x03\xE8", 2);
        c->st = CLOSING;
      }
    }
    else if ( (CLOSING == c->st) && (8 == op) )
      c->st = DONE;
    else
      return -1;
    memmove (c->in, c->in + h + n, c->in_len - h - n);
    c->in_len -= h + n;
    if (DONE == c->st)
      return 0;
  }
}


int
main (int argc, char **argv)
{
  struct sockaddr_in a;
  struct conn *conns;
  struct pollfd *fds;
  int n_conns, i, done = 0, opened = 0;
  long total;
  char req[256];
  double t0, t_open = 0, t;

  if (6 != argc)
  {
    fprintf (stderr, "usage: %s HOST PORT CONNECTIONS MESSAGES SIZE\n", argv[0]);
    return 2;
  }
  memset (&a, 0, sizeof (a));
  a.sin_family = AF_INET;
  a.sin_port = htons ((uint16_t) atoi (argv[2]));
  n_conns = atoi (argv[3]);
  messages = atoi (argv[4]);
  size = (size_t) atol (argv[5]);
  if ( (1 != inet_pton (AF_INET, argv[1], &a.sin_addr)) || (n_conns < 1) ||
       (messages < 1) || (size > 65535) )
  {
    fprintf (stderr, "bad arguments\n");
    return 2;
  }
  in_cap = size + 4096;
  payload = malloc (size + 1);
  conns = calloc ((size_t) n_conns, sizeof (*conns));
  fds = calloc ((size_t) n_conns, sizeof (*fds));
  if ( (NULL == payload) || (NULL == conns) || (NULL == fds) )
    return 1;
  for (i = 0; i < (int) size; i++)
    payload[i] = (uint8_t) (i * 131 + 7);
  snprintf (req, sizeof (req),
            "GET / HTTP/1.1\r\nHost: %s:%s\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n", argv[1], argv[2]);

  t0 = now_s ();
  for (i = 0; i < n_conns; i++)
  {
    struct conn *c = &conns[i];
    int one = 1;

    c->fd = socket (AF_INET, SOCK_STREAM, 0);
    if (c->fd < 0)
      fail ("socket", i);
    if (0 != connect (c->fd, (struct sockaddr *) &a, sizeof (a)))
      fail ("connect", i);
    (void) setsockopt (c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof (one));
    (void) fcntl (c->fd, F_SETFL, fcntl (c->fd, F_GETFL) | O_NONBLOCK);
    c->out = malloc (size + 16 > sizeof (req) ? size + 16 : sizeof (req));
    c->in = malloc (in_cap);
    if ( (NULL == c->out) || (NULL == c->in) )
      return 1;
    memcpy (c->out, req, strlen (req));
    c->out_len = strlen (req);
  }

  while (done < n_conns)
  {
    for (i = 0; i < n_conns; i++)
    {
      fds[i].fd = (DONE == conns[i].st) ? -1 : conns[i].fd;
      fds[i].events = POLLIN | ((conns[i].out_off < conns[i].out_len) ? POLLOUT : 0);
      fds[i].revents = 0;
    }
    if (poll (fds, (nfds_t) n_conns, 10000) <= 0)
    {
      fprintf (stderr, "stalled: %d of %d connections done\n", done, n_conns);
      return 1;
    }
    for (i = 0; i < n_conns; i++)
    {
      struct conn *c = &conns[i];
      enum state before = c->st;
      ssize_t r;

      if (0 != (fds[i].revents & POLLOUT))
      {
        r = send (c->fd, c->out + c->out_off, c->out_len - c->out_off, 0);
        if ( (r < 0) && (EAGAIN != errno) )
          fail ("send", i);
        if (r > 0)
          c->out_off += (size_t) r;
      }
      if (0 != (fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
      {
        r = recv (c->fd, c->in + c->in_len, in_cap - c->in_len, 0);
        if (0 == r)
          fail ("closed by the server", i);
        if ( (r < 0) && (EAGAIN != errno) )
          fail ("recv", i);
        if (r > 0)
        {
          c->in_len += (size_t) r;
          if (0 != parse (c))
            fail ("unexpected reply", i);
        }
      }
      if ( (HANDSHAKE == before) && (HANDSHAKE != c->st) && (++opened == n_conns) )
        t_open = now_s () - t0;
      if ( (DONE == c->st) && (DONE != before) )
      {
        close (c->fd);
        done++;
      }
    }
  }
  t = now_s () - t0;
  total = (long) n_conns * messages;
  printf ("%d connections open in %.2f s; %ld round trips of %zu bytes in %.2f s: "
          "%.0f msg/s, %.1f MB/s each way\n", n_conns, t_open, total, size, t,
          total / t, total * (double) size / t / 1e6);
  return 0;
}
