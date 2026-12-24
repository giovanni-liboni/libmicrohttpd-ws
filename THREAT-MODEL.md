# Threat model: libmicrohttpd-ws
<!-- threat-model-format: 1 -->

## System
A C library that adds RFC 6455 WebSocket server support to GNU libmicrohttpd (>= 1.0): it answers the
upgrade handshake, then one I/O thread per `mhd_ws_server` parses client frames and writes queued frames
for all connections with `poll()`. Applications link it (static or shared) and call it from their MHD
request handler; with HTTPS, MHD and GnuTLS terminate TLS and relay the upgraded stream over a socketpair.
Ships: `src/mhd_ws.c`, `src/sha1.c`, `include/mhd_ws.h`, the CMake and pkg-config files. Does not ship:
`tests/`, `src/example/` (an echo server for demos and tests), CI files.

## Principals
- P1 Remote client: any party that can reach the application's HTTP port, on the internet (assumed).
  Controls: the HTTP request headers of the handshake (`Upgrade`, `Connection`, `Sec-WebSocket-Key`,
  `Sec-WebSocket-Version`, `Origin`), every byte after the 101, how fast it reads, when it goes silent,
  and how many connections it opens. Trusted for: nothing.
- P2 Pull-request author: anyone on GitHub. Controls: the code and workflow files of a pull request,
  which CI builds and runs. Trusted for: nothing.
- P3 Application: the program that embeds the library. Controls: `struct mhd_ws_options`, the callbacks,
  the data and close codes passed to `mhd_ws_send`, `mhd_ws_broadcast`, `mhd_ws_close`, and the
  MHD daemon options. Trusted for: everything it configures; it must follow the API contract in
  `include/mhd_ws.h`.
- P4 libmicrohttpd and GnuTLS: trusted dependencies. Provide the upgraded socket, the bytes read past
  the request (`extra_in`), and TLS.
- P5 Maintainer: runs the scheduled and manual workflows that hold secrets. Trusted.

## Assets
- A1 Integrity of the application process: memory corruption from P1 input can mean code execution.
- A2 Availability of the server: one I/O thread serves every connection, so a crash, hang, or
  busy loop affects all clients; memory per connection must stay within the configured limits.
- A3 Correctness of delivery: `on_message` gets only complete messages within `max_message_size`, and
  text messages are valid UTF-8, so applications can rely on it.
- A4 CI secrets: `COVERITY_SCAN_TOKEN`, `COVERITY_SCAN_EMAIL`, and the workflow `GITHUB_TOKEN`.

## Wanted
- W1 Memory corruption (out-of-bounds read or write, use after free, double free, integer overflow
  of a length) reachable from bytes P1 sends. Where: S1, S2, S3. Why: SECURITY.md, in scope.
- W2 A crash, hang, or busy loop of the I/O thread that P1 can cause. Where: S1, S3. Why: SECURITY.md.
- W3 Memory or queue use per connection above `max_message_size` and `max_queue_bytes`, or growth
  without bound in any other per-connection or per-server structure. Where: S1, S3. Why: SECURITY.md.
- W4 A message delivered to `on_message` that is incomplete, over the limit, or invalid UTF-8 for text,
  or frames of one message mixed with another. Where: S1. Why: A3 (assumed).
- W5 A connection that never ends: a client that defeats the idle, send, or close timeouts and keeps
  its slot. Where: S3. Why: A2 (assumed).
- W6 A data race or use after free between application threads calling the API and the I/O thread,
  when the application follows the documented contract. Where: S4. Why: A1, A2 (assumed).
- W7 A pull request that can read A4 or write to the repository. Where: S5. Why: A4 (assumed).

## Not wanted
- N1 Missing check of the `Origin` header (cross-site WebSocket hijacking): the application must check
  it before calling `mhd_ws_upgrade`. Reason: handled by the application.
  Source: SECURITY.md, "Scope"; README.md, "Check the Origin"; `include/mhd_ws.h` `mhd_ws_upgrade`.
- N2 Defects in libmicrohttpd or GnuTLS. Reason: report upstream. Source: SECURITY.md, "Scope".
- N3 Use of a `struct mhd_ws_conn` after its close callback returned, or blocking or calling
  `mhd_ws_server_shutdown` from a callback. Reason: application misuse of a documented contract.
  Source: `include/mhd_ws.h` (`struct mhd_ws_conn`, `mhd_ws_close_cb`, callback rules at the top).

## Validation
- V1 A finding names the bytes (or handshake request) that P1 sends, in order, and the path through
  `consume`/`process_input` or `mhd_ws_upgrade` to the faulty operation.
- V2 A memory-safety or limit finding is checked with the libFuzzer harness `tests/fuzz/fuzz_frames.c`
  (ASan + UBSan; build: `tests/fuzz/README.md`): the finding gives an input file that makes it fail.
- V3 A denial of service counts when one client, or a number of connections within the MHD connection
  limit, makes the server use more than the configured limits or stalls other clients. Load that
  only scales with the number of connections the application allows is not a finding (assumed).
- V4 The tests are `ctest --test-dir build` and `tests/autobahn/run.sh` (protocol conformance).

## Surfaces
### S1 Frame parser
- paths: `src/mhd_ws.c`
- reached by: P1
- input: every byte after the 101, in pieces of any size, including the `extra_in` bytes MHD read
  past the request (`on_upgraded`).
- invariants:
  - I1 A frame's payload length is compared with the bytes buffered before the payload is unmasked
    or copied. Enforced: `src/mhd_ws.c` `process_input` (`avail - hl < len`).
  - I2 A data frame whose length would make the message exceed `max_message_size` is answered with
    1009 and skipped without buffering. Enforced: `src/mhd_ws.c` `process_input` (`rskip`).
  - I3 Control frames are final and at most 125 bytes; RSV bits are 0; client frames are masked; a
    64-bit length has its top bit clear. Enforced: `src/mhd_ws.c` `process_input`.
  - I4 Text messages and Close reasons are strict UTF-8 before delivery. Enforced: `src/mhd_ws.c`
    `utf8_valid`, `close_reply`.
  - I5 After a protocol error or a Close, input is no longer parsed (`input_done`). Enforced:
    `src/mhd_ws.c` `consume`, `handle_readable`.
- sinks: `memcpy` and `realloc` of `conn->msg` and `conn->rbuf`, `unmask`, the `on_message` call.

### S2 Handshake
- paths: `src/mhd_ws.c`, `src/sha1.c`
- reached by: P1 (before the upgrade)
- input: the request headers listed under P1.
- invariants:
  - I6 The upgrade needs `Upgrade: websocket`, `Connection: upgrade` (as tokens), version `13`, and a
    24-character key; otherwise 400 or 426. Enforced: `src/mhd_ws.c` `upgrade_headers_ok`, `has_token`,
    `mhd_ws_upgrade`.
  - I7 The accept value is computed from exactly 24 key bytes into a fixed 29-byte buffer.
    Enforced: `src/mhd_ws.c` `accept_key`; `src/sha1.c` `mhd_ws_sha1`.
- sinks: `accept_key` buffers, `MHD_create_response_for_upgrade`.

### S3 Connection lifecycle and timeouts
- paths: `src/mhd_ws.c`
- reached by: P1 (timing, reading speed, silence, connection count), P3 (options)
- input: when the client reads, writes, and closes; how many connections it holds.
- invariants:
  - I8 A connection whose queue does not drain within `send_timeout_ms`, that is silent for twice
    `idle_timeout_ms` (a Ping is sent after the first), or that does not answer our Close within
    `close_timeout_ms`, is dropped. Enforced: `src/mhd_ws.c` `update_state_locked`.
  - I9 Each queued frame counts its wire bytes plus `FRAME_OVERHEAD` against `max_queue_bytes`; a
    full queue rejects new frames (Close frames excepted) and, with `MHD_WS_QUEUE_FULL_CLOSE`, drops
    the connection; Pong replies go through the same check. Enforced: `src/mhd_ws.c`
    `enqueue_locked`, `frame_cost`; checked by `tests/test_queue.c`.
  - I10 Each read round is bounded (`READ_ROUNDS` x `READ_CHUNK`), so one client cannot hold the I/O
    thread. Enforced: `src/mhd_ws.c` `handle_readable`.
- sinks: `realloc` of the poll arrays in `io_thread`, `finish` (frees the connection).

### S4 Application API
- paths: `include/mhd_ws.h`, `src/mhd_ws.c`
- reached by: P3 (from any thread), with data that may come from P1 (echo, broadcast)
- input: arguments of `mhd_ws_send`, `mhd_ws_broadcast`, `mhd_ws_close`, `mhd_ws_queued_bytes`,
  `mhd_ws_server_shutdown`, `mhd_ws_server_destroy`.
- invariants:
  - I11 Queues and the connection list are only changed with `ws->lock` held. Enforced:
    `src/mhd_ws.c` `enqueue_locked`, `finish`, `mhd_ws_broadcast`.
  - I12 A frame shared by several queues is reference-counted and freed by the last user.
    Enforced: `src/mhd_ws.c` `frame_unref`.
- sinks: `frame_new` (length encoding), the shared frame refcount.

### S5 Build and CI
- paths: `.github/workflows/**`, `.clusterfuzzlite/**`, `CMakeLists.txt`, `tests/**`
- reached by: P2 (pull requests run `devbox.yml` and `codeql.yml`), P5 (scheduled and manual runs)
- input: the code and workflow files of a pull request.
- invariants:
  - I13 Workflows that hold secrets run only on `schedule` or `workflow_dispatch`, from the default
    branch. Enforced: `.github/workflows/coverity.yml`, `.github/workflows/cflite.yml` (`on:`).
  - I14 Every workflow declares its token permissions (read-only contents unless it needs more),
    and third-party actions are pinned to a commit. Enforced: `permissions:` and `uses:` lines in
    `.github/workflows/*.yml`.
- sinks: `secrets.*`, `GITHUB_TOKEN`, the bundled libmicrohttpd download (pinned by SHA-256 in
  `CMakeLists.txt` and `.clusterfuzzlite/Dockerfile`).

## Global invariants
- G1 Per connection, buffered input stays within one frame of at most `max_message_size` + 14 bytes,
  and the reassembly buffer within `max_message_size`. Enforced: `src/mhd_ws.c` `process_input`,
  `consume`; checked by `tests/fuzz/fuzz_frames.c`.
- G2 Callbacks run only on the I/O thread, never with `ws->lock` held. Enforced: `src/mhd_ws.c`
  `process_input` (`on_message`), `finish` (`on_close`).
