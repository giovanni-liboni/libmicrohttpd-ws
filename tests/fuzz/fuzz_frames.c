/*
 * libFuzzer harness for the frame parser: what a client sends is untrusted.
 * SPDX-License-Identifier: LGPL-2.1-only
 *
 * The input is fed to consume(), the entry point the I/O thread uses, in
 * pieces whose sizes come from the input itself (frames split across reads).
 * Messages are echoed, so the send queue and its limits run too.
 * Build: cmake -DMHD_WS_FUZZ=ON -DCMAKE_C_COMPILER=clang; see tests/fuzz/README.md.
 */
#include "../../src/mhd_ws.c" /* the parser is static: compile it in */

#include <assert.h>

static struct mhd_ws_server server;


static void
on_message (void *cls, struct mhd_ws_conn *conn, void *req_cls,
            enum mhd_ws_type type, const void *data, size_t len)
{
  (void) cls; (void) req_cls;
  assert (len <= server.opt.max_message_size);
  assert ( (MHD_WS_BINARY == type) || utf8_valid (data, len) );
  (void) mhd_ws_send (conn, type, data, len);
}


int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size);

int
LLVMFuzzerTestOneInput (const uint8_t *data, size_t size)
{
  struct mhd_ws_conn conn;
  size_t off = 1, piece;

  if (NULL == server.on_message)
  {
    pthread_mutex_init (&server.lock, NULL);
    server.on_message = &on_message;
    server.opt.max_message_size = 64 * 1024; /* small: the limits get hit */
    server.opt.max_queue_bytes = 256 * 1024;
    server.wake_pending = true; /* no I/O thread: never write to the pipe */
  }
  if (0 == size)
    return 0;
  memset (&conn, 0, sizeof (conn));
  conn.ws = &server;
  conn.sock = -1;
  /* the first byte picks the read size: 1 byte at a time up to whole input */
  piece = 1 + (size_t) data[0] * data[0];
  while ( (off < size) && ! conn.input_done && ! conn.dead )
  {
    size_t n = (size - off < piece) ? size - off : piece;
    size_t want = conn.rlen + n;

    if (want > conn.rcap)
    {
      uint8_t *grown = realloc (conn.rbuf, want);

      if (NULL == grown)
        break;
      conn.rbuf = grown;
      conn.rcap = want;
    }
    memcpy (conn.rbuf + conn.rlen, data + off, n);
    conn.rlen += n;
    off += n;
    consume (&conn);
    /* what stays buffered is one incomplete frame, never above the limit */
    assert ( (0 == conn.rlen) || (conn.rlen < conn.rneed) );
    assert (conn.rneed <= server.opt.max_message_size + 14);
    assert (conn.msg_cap <= server.opt.max_message_size);
  }
  pthread_mutex_lock (&server.lock);
  discard_queue_locked (&conn, false);
  pthread_mutex_unlock (&server.lock);
  free (conn.rbuf);
  free (conn.msg);
  return 0;
}
