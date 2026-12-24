# Security policy

## Supported versions

Only the latest `master` gets security fixes until the first release.

## Reporting a vulnerability

Please report privately, not in a public issue:

- on GitHub: **Security → Report a vulnerability** in this repository, or
- by email to https://github.com/giovanni-liboni.

Include the version (commit), what an attacker can do, and a reproducer if you have one (a byte
stream for the frame parser is ideal: see `tests/fuzz/`). You will get an answer within a week;
a fix is released, and then the report made public, by agreement with you.

## Scope

In scope: anything a WebSocket client can do to a server using this library, such as memory
corruption, crashes, hangs, or using more memory than `max_message_size` and `max_queue_bytes`
allow.

Not a vulnerability in this library:

- a missing `Origin` check: the application must do it (see the README, "Check the Origin");
- bugs in libmicrohttpd or GnuTLS: report those upstream.
