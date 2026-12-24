/*
 * The send queue's memory stays within max_queue_bytes even when it fills
 * with tiny frames: a client floods empty Pings and never reads, so every
 * Pong stays queued. Each Pong is 2 bytes on the wire but a node and a frame
 * on the heap; the limit must count those too.
 * SPDX-License-Identifier: LGPL-2.1-only
 */
#include "../src/mhd_ws.c" /* the parser and queue are static: compile them in */

#include <stdio.h>

static void
on_message (void *cls, struct mhd_ws_conn *conn, void *req_cls,
            enum mhd_ws_type type, const void *data, size_t len)
{
  (void) cls; (void) conn; (void) req_cls; (void) type; (void) data; (void) len;
}


int
main (void)
{
  static const uint8_t ping[] = { 0x89, 0x80, 1, 2, 3, 4 }; /* empty, masked */
  const size_t pings = 100000;
  struct mhd_ws_server server;
  struct mhd_ws_conn conn;
  size_t i, nodes = 0, heap = 0;
  struct qnode *n;

  memset (&server, 0, sizeof (server));
  pthread_mutex_init (&server.lock, NULL);
  server.on_message = &on_message;
  server.opt.max_message_size = 64 * 1024;
  server.opt.max_queue_bytes = 64 * 1024;
  server.opt.on_queue_full = MHD_WS_QUEUE_FULL_REJECT; /* keep the full queue */
  server.wake_pending = true; /* no I/O thread: never write to the pipe */

  memset (&conn, 0, sizeof (conn));
  conn.ws = &server;
  conn.sock = -1; /* nothing is written: the queue only grows */
  conn.rcap = sizeof (ping) * pings;
  conn.rbuf = malloc (conn.rcap);
  if (NULL == conn.rbuf)
    return 1;
  for (i = 0; i < pings; i++)
    memcpy (conn.rbuf + i * sizeof (ping), ping, sizeof (ping));
  conn.rlen = conn.rcap;
  conn.rneed = 2;
  consume (&conn);

  for (n = conn.qhead; NULL != n; n = n->next)
  {
    nodes++;
    heap += sizeof (*n) + sizeof (*n->frame) + n->frame->len;
  }
  printf ("%zu Pongs queued, %zu heap bytes (limit %zu)\n", nodes, heap,
          server.opt.max_queue_bytes);
  /* before the fix: 32768 Pongs, about 1.1 MB, for a 64 KiB limit */
  if ( (0 == nodes) || (heap > server.opt.max_queue_bytes) ||
       (conn.queued_bytes > server.opt.max_queue_bytes) )
  {
    fprintf (stderr, "FAIL: the queue holds more memory than max_queue_bytes\n");
    return 1;
  }
  discard_queue_locked (&conn, false);
  free (conn.rbuf);
  return 0;
}
