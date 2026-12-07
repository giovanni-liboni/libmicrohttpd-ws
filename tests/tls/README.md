Self-signed certificate and key **for tests only** (localhost, 127.0.0.1; valid 100 years).
Never use them for a real server. Regenerate with GnuTLS's `certtool` (in the devbox shell):

```sh
certtool --generate-privkey --key-type ecdsa --curve secp256r1 --no-text --outfile key.pem
certtool --generate-self-signed --load-privkey key.pem --template cert.cfg --no-text --outfile cert.pem
```

LibreSSL's `openssl req` (the macOS default) writes a key that GnuTLS refuses to load.
