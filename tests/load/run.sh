#!/usr/bin/env bash
# Load test: the example echo server against ws_load (both from BUILD_DIR).
#   tests/load/run.sh [BUILD_DIR [CONNECTIONS [MESSAGES [SIZE]]]]
# Defaults: build, 1000 connections, 200 round trips each, 1024 bytes.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$(cd "${1:-$root/build}" && pwd)
conns=${2:-1000} msgs=${3:-200} size=${4:-1024}
port=${PORT:-9002}
ulimit -n $((conns + 256)) 2>/dev/null || ulimit -n "$(ulimit -Hn)"

# the example stops when stdin closes: hold a FIFO open, close it at exit
fifo=$(mktemp -u) && mkfifo "$fifo"
"$build/src/example/main" "$port" "$root/src/example/www" < "$fifo" > "$build/load-server.log" 2>&1 &
server=$!
exec 3> "$fifo" && rm -f "$fifo"
trap 'exec 3>&-; wait $server 2>/dev/null || true' EXIT
for _ in $(seq 50); do
  (echo > "/dev/tcp/127.0.0.1/$port") 2>/dev/null && break
  sleep 0.1
done
"$build/ws_load" 127.0.0.1 "$port" "$conns" "$msgs" "$size"
