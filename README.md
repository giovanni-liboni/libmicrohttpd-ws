<!-- PROJECT SHIELDS -->
<!--
*** I'm using markdown "reference style" links for readability.
*** Reference links are enclosed in brackets [ ] instead of parentheses ( ).
*** See the bottom of this document for the declaration of the reference variables
*** for contributors-url, forks-url, etc. This is an optional, concise syntax you may use.
*** https://www.markdownguide.org/basic-syntax/#reference-style-links
-->
[![Contributors][contributors-shield]][contributors-url]
[![Forks][forks-shield]][forks-url]
[![Stargazers][stars-shield]][stars-url]
[![Issues][issues-shield]][issues-url]
[![MIT License][license-shield]][license-url]

<!-- PROJECT LOGO -->
<br />
<p align="center">
  <h3 align="center">Libmicrohttpd WS</h3>
  <p align="center">
    An extension of the GNU Libmicrohttpd library for Websocket support
  </p>
</p>



<!-- TABLE OF CONTENTS -->
<details open="open">
  <summary>Table of Contents</summary>
  <ol>
    <li>
      <a href="#about-the-project">About The Project</a>
      <ul>
        <li><a href="#built-with">Built With</a></li>
      </ul>
    </li>
    <li>
      <a href="#getting-started">Getting Started</a>
      <ul>
        <li><a href="#prerequisites">Prerequisites</a></li>
        <li><a href="#build-and-test">Build and test</a></li>
      </ul>
    </li>
    <li><a href="#usage">Usage</a></li>
    <li><a href="#contributing">Contributing</a></li>
    <li><a href="#license">License</a></li>
    <li><a href="#contact">Contact</a></li>
    <li><a href="#acknowledgements">Acknowledgements</a></li>
  </ol>
</details>



<!-- ABOUT THE PROJECT -->
## About The Project

A small C library that adds [WebSocket](https://datatracker.ietf.org/doc/html/rfc6455) server support to
[GNU libmicrohttpd](https://www.gnu.org/software/libmicrohttpd/) **1.0.11**, using libmicrohttpd's official
HTTP "upgrade" API. libmicrohttpd itself is not modified.

Earlier versions of this project were a patched fork of libmicrohttpd 0.9.26; that fork is still available in the git history.

Supported: the RFC 6455 handshake (version 13), text and binary messages, fragmented messages,
ping/pong, the closing handshake, strict UTF-8 validation of text messages, a maximum message
size, broadcast to all clients, and a clean shutdown.
Not supported: extensions (e.g. `permessage-deflate`), subprotocol negotiation, Windows.

<!-- GETTING STARTED -->
## Getting Started

### Prerequisites

* CMake >= 3.16, make, a C11 compiler, pkg-config
* For HTTPS only: GnuTLS (development files)
* Network access at configure time: CMake downloads `libmicrohttpd-1.0.11.tar.gz` from ftp.gnu.org and checks its SHA-256

The [devbox](https://www.jetify.com/devbox) environment in this repository provides all of them:
```sh
devbox shell
```

### Build and test

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

This builds libmicrohttpd 1.0.11 (static, without HTTPS), the `mhd_ws` static library, the example, and the tests.

For HTTPS and `wss://`, configure with `-DMHD_WS_HTTPS=ON`. This builds libmicrohttpd with GnuTLS (found with
pkg-config) and adds the TLS tests:

```sh
cmake -S . -B build -DMHD_WS_HTTPS=ON
```

Protocol conformance is checked with the [Autobahn|Testsuite](https://github.com/crossbario/autobahn-testsuite)
against the example echo server (needs Docker; CI runs it on every pull request):

```sh
tests/autobahn/run.sh build       # ws://,  report in build/autobahn/reports/servers/index.html
tests/autobahn/run.sh build tls   # wss://, needs -DMHD_WS_HTTPS=ON; report in build/autobahn-tls/
```

All 301 cases pass, over both `ws://` and `wss://`. Cases 12 and 13 (permessage-deflate) are skipped, because compression is not supported.

The frame parser is fuzzed with libFuzzer, AddressSanitizer and UndefinedBehaviorSanitizer (clang on Linux; CI runs
it for 2 minutes on every push): see [`tests/fuzz/README.md`](tests/fuzz/README.md).

`tests/load/run.sh build [CONNECTIONS [MESSAGES [SIZE]]]` runs the example echo server against `ws_load`, which opens
the connections at once and checks every echo. On Linux (18 cores, one I/O thread), 1000 connections do about
250,000 round trips of 1 KiB per second, and 10,000 connections open in about a second and do about 150,000
small round trips per second. CI runs 4000 connections.

### Install

`mhd_ws` installs as a static (default) or shared library with a pkg-config file and a CMake package. Build it
against an installed libmicrohttpd >= 1.0, so that both refer to a libmicrohttpd that is actually installed:

```sh
cmake -S . -B build -DMHD_WS_USE_SYSTEM_MHD=ON -DBUILD_SHARED_LIBS=ON -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build build -j
sudo cmake --install build      # lib/libmhd_ws.so.1, include/mhd_ws.h, lib/pkgconfig/mhd_ws.pc
```

Then build applications with `pkg-config --cflags --libs mhd_ws`, or in CMake:

```cmake
find_package(mhd_ws 1.0 REQUIRED)   # finds libmicrohttpd with pkg-config
target_link_libraries(app PRIVATE mhd_ws::mhd_ws)
```

With `MHD_WS_USE_SYSTEM_MHD=ON`, HTTPS support depends on how that libmicrohttpd was built. The shared library
exports only the functions in `mhd_ws.h`. `tests/install/run.sh build` checks the whole flow: libmicrohttpd
installed as a shared library, `mhd_ws` built shared against it with the tests, then the install, the exported
symbols, and programs built with pkg-config and with `find_package`. If `build` was configured with
`MHD_WS_HTTPS=ON`, all of it uses HTTPS: libmicrohttpd, the TLS tests and the programs.

<!-- USAGE EXAMPLES -->
## Usage

```c
#include <mhd_ws.h>

static struct mhd_ws_server *ws;

static void on_message (void *cls, struct mhd_ws_conn *conn, void *req_cls,
                        enum mhd_ws_type type, const void *data, size_t len)
{
  mhd_ws_send (conn, type, data, len);          /* echo */
}

static enum MHD_Result handler (void *cls, struct MHD_Connection *c, const char *url,
                                const char *method, const char *version, const char *upload,
                                size_t *upload_size, void **req_cls)
{
  if (mhd_ws_is_upgrade_request (c, method))
    return mhd_ws_upgrade (ws, c);              /* *req_cls goes to the callbacks */
  /* ... normal HTTP handling ... */
}

int main (void)
{
  ws = mhd_ws_server_create (&on_message, NULL, NULL, NULL); /* NULL = default limits */
  struct MHD_Daemon *d = MHD_start_daemon (MHD_ALLOW_UPGRADE | MHD_USE_AUTO
                                           | MHD_USE_INTERNAL_POLLING_THREAD,
                                           9090, NULL, NULL, &handler, NULL, MHD_OPTION_END);
  /* ... */
  mhd_ws_server_shutdown (ws);                  /* before MHD_stop_daemon */
  MHD_stop_daemon (d);
  mhd_ws_server_destroy (ws);                   /* after it */
}
```

### Check the Origin

Browsers let any web page open a WebSocket to any server, and send the user's cookies with it. If your server
trusts those cookies, a malicious page can act as the user (cross-site WebSocket hijacking). The library does not
check the `Origin` header, because only the application knows which pages may connect. Check it in the access
handler before `mhd_ws_upgrade`, and refuse the others (403). The example server accepts only pages served by
itself; clients other than browsers send no `Origin`:

```c
const char *origin = MHD_lookup_connection_value (c, MHD_HEADER_KIND, MHD_HTTP_HEADER_ORIGIN);
const char *host = MHD_lookup_connection_value (c, MHD_HEADER_KIND, MHD_HTTP_HEADER_HOST);
const char *sep = (NULL != origin) ? strstr (origin, "://") : NULL;

if ( (NULL != origin) &&
     ( (NULL == sep) || (NULL == host) || (0 != strcasecmp (sep + 3, host)) ) )
  return forbidden (c);                         /* another site's page */
return mhd_ws_upgrade (ws, c);
```

WebSocket connections count against libmicrohttpd's `MHD_OPTION_CONNECTION_LIMIT` until they close. Its default
is about 1000 (`FD_SETSIZE`): beyond that, new clients wait in the listen queue and time out. Set it to the number
of clients you expect (and raise the process's open-file limit to match); `MHD_OPTION_PER_IP_CONNECTION_LIMIT`
bounds what one address can take.

### Per-connection data

The callbacks are set once per server. Per-connection data is libmicrohttpd's own `req_cls`: whatever the access
handler leaves in `*req_cls` is passed to `on_message` and `on_close`. The application owns it and frees it in its
`MHD_OPTION_NOTIFY_COMPLETED` callback, which libmicrohttpd calls after `on_close`, and also when a handshake fails
and the connection never opens. The library allocates nothing per request.

Each `mhd_ws_server` has one I/O thread that serves all its connections with `poll()`, and the callbacks run on it:
keep them short, and hand slow work to your own threads. `mhd_ws_send`, `mhd_ws_broadcast` and `mhd_ws_close` only queue frames: they never block on the network and can be
called from any thread, as long as the connection's close callback has not returned yet.

### Limits and backpressure

Limits are set per server with `struct mhd_ws_options`. Zero-initialize it; every field left at 0 takes its default.

| Field | Default | Meaning |
|---|---|---|
| `max_message_size` | 16 MiB | Largest message accepted from a client; bigger closes with 1009 |
| `max_queue_bytes` | 4 MiB | Bytes that may wait in one connection's send queue (each frame also counts a fixed overhead, 64 bytes on 64-bit systems) |
| `close_timeout_ms` | 5000 | Time the client has to answer the server's Close; also the shutdown grace period |
| `send_timeout_ms` | 30000 | A queued write that makes no progress for this long drops the connection |
| `on_queue_full` | `MHD_WS_QUEUE_FULL_CLOSE` | `CLOSE` drops a client whose queue is full; `REJECT` drops only the message (the send returns -1) |
| `idle_timeout_ms` | 30000 | With no input for this long, the server sends a Ping; with still nothing for as long again, it drops the connection |

```c
struct mhd_ws_options opt = { .max_queue_bytes = 1024 * 1024,
                              .on_queue_full = MHD_WS_QUEUE_FULL_REJECT };
ws = mhd_ws_server_create (&on_message, NULL, NULL, &opt);
```

A producer that can send faster than clients read should pace itself with `mhd_ws_queued_bytes (conn)`, which
works like a browser's `bufferedAmount`. Wait while it is high, instead of relying on the queue limit. The full API is documented in [`include/mhd_ws.h`](include/mhd_ws.h).

### Migrating from the 0.9.26 fork

| Old (fork) | New |
|---|---|
| `WS_upgrade_request(connection)` | `mhd_ws_is_upgrade_request(connection, method)` |
| `WS_start(connection, rcv, snd, fwc, cls)` | callbacks in `mhd_ws_server_create`, then `mhd_ws_upgrade(ws, connection)`; per-connection `cls` → MHD's `req_cls` |
| `WS_send(connection, data, len, WS_TEXT)` | `mhd_ws_send(conn, MHD_WS_TEXT, data, len)` |
| `rcv` returning data to send / `WS_TEXT_TO_ALL` | call `mhd_ws_send` / `mhd_ws_broadcast` from `on_message` |
| `snd` sender thread callback | your own thread calling `mhd_ws_send` |
| `fwc` free callback | free `req_cls` in MHD's `MHD_OPTION_NOTIFY_COMPLETED` callback |
| `MHD_USE_THREAD_PER_CONNECTION` | any internal-thread mode, plus `MHD_ALLOW_UPGRADE` |
| no limits | `struct mhd_ws_options` passed to `mhd_ws_server_create` |

### Example: Echo server

```sh
cmake --build build --target run_main
```

Then open [localhost:9090](http://localhost:9090). Or run `build/src/example/main PORT [WWW_DIR [CERT KEY]]` directly.

### HTTPS

Nothing changes in the WebSocket code: start the daemon with `MHD_USE_TLS` and a certificate, as for any
libmicrohttpd HTTPS server, and clients connect with `wss://`:

```c
d = MHD_start_daemon (MHD_USE_TLS | MHD_ALLOW_UPGRADE | MHD_USE_AUTO | MHD_USE_INTERNAL_POLLING_THREAD,
                      443, NULL, NULL, &handler, NULL,
                      MHD_OPTION_HTTPS_MEM_CERT, cert_pem,
                      MHD_OPTION_HTTPS_MEM_KEY, key_pem,
                      MHD_OPTION_END);
```

With TLS, libmicrohttpd decrypts in its own thread and relays the bytes through a local socket pair. Each message
therefore takes one extra copy, and `mhd_ws_queued_bytes` does not count what libmicrohttpd buffers in the relay
(about 64 KiB per connection, as measured in the tests). The example serves HTTPS with
`build/src/example/main 9090 src/example/www tests/tls/cert.pem tests/tls/key.pem`. That certificate is
self-signed and for tests only.

<!-- CONTRIBUTING -->
## Contributing

Contributions are what make the open source community such an amazing place to learn, inspire, and create. Any contributions you make are **greatly appreciated**.

1. Fork the Project
2. Create your Feature Branch (`git checkout -b feature/AmazingFeature`)
3. Commit your Changes (`git commit -m 'Add some AmazingFeature'`)
4. Push to the Branch (`git push origin feature/AmazingFeature`)
5. Open a Pull Request

To report a vulnerability, see [SECURITY.md](SECURITY.md).

<!-- LICENSE -->
## License

Distributed under the LGPLv2.1. See `LICENSE` for more information.

<!-- CONTACT -->
## Contact

Giovanni Liboni - https://github.com/giovanni-liboni

Project Link: [https://github.com/giovanni-liboni/libmicrohttpd-ws](https://github.com/giovanni-liboni/libmicrohttpd-ws)

<!-- ACKNOWLEDGEMENTS -->
## Acknowledgements
* [GNU Libmicrohttpd](http://www.gnu.org/software/libmicrohttpd)
* [Best-README-Template](https://github.com/othneildrew/Best-README-Template/blob/master/README.md)
* [Choose an Open Source License](https://choosealicense.com)


<!-- MARKDOWN LINKS & IMAGES -->
<!-- https://www.markdownguide.org/basic-syntax/#reference-style-links -->
[contributors-shield]: https://img.shields.io/github/contributors/giovanni-liboni/libmicrohttpd-ws.svg?style=for-the-badge
[contributors-url]: https://github.com/giovanni-liboni/libmicrohttpd-ws/graphs/contributors
[forks-shield]: https://img.shields.io/github/forks/giovanni-liboni/libmicrohttpd-ws.svg?style=for-the-badge
[forks-url]: https://github.com/giovanni-liboni/libmicrohttpd-ws/network/members
[stars-shield]: https://img.shields.io/github/stars/giovanni-liboni/libmicrohttpd-ws.svg?style=for-the-badge
[stars-url]: https://github.com/giovanni-liboni/libmicrohttpd-ws/stargazers
[issues-shield]: https://img.shields.io/github/issues/giovanni-liboni/libmicrohttpd-ws.svg?style=for-the-badge
[issues-url]: https://github.com/giovanni-liboni/libmicrohttpd-ws/issues
[license-shield]: https://img.shields.io/github/license/giovanni-liboni/libmicrohttpd-ws.svg?style=for-the-badge
[license-url]: https://github.com/giovanni-liboni/libmicrohttpd-ws/blob/master/LICENSE

