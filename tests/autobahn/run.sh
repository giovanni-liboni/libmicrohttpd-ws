#!/usr/bin/env bash
# Run the Autobahn|Testsuite fuzzing client against the example echo server.
#   tests/autobahn/run.sh [BUILD_DIR]     (needs Docker; report in BUILD_DIR/autobahn)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
build=$(cd "${1:-$root/build}" && pwd)
out="$build/autobahn"
port=9001
image=crossbario/autobahn-testsuite:25.10.1@sha256:519915fb568b04c9383f70a1c405ae3ff44ab9e35835b085239c258b6fac3074

rm -rf "$out" && mkdir -p "$out"
# the example stops when stdin closes: keep it open until we kill it
tail -f /dev/null | "$build/src/example/main" "$port" "$root/src/example/www" > "$out/server.log" 2>&1 &
server=$!
trap 'kill $server 2>/dev/null || true' EXIT
sleep 1

if [ "$(uname)" = Linux ]; then
  net=--network=host; host=127.0.0.1
else
  net=--network=bridge; host=host.docker.internal   # Docker Desktop / OrbStack
fi
sed "s/SERVER/$host:$port/" "$here/fuzzingclient.json" > "$out/fuzzingclient.json"
docker run --rm "$net" -v "$out:/work" -w /work "$image" \
  wstest -m fuzzingclient -s /work/fuzzingclient.json > "$out/wstest.log" 2>&1 \
  || { tail -20 "$out/wstest.log"; exit 1; }

python3 "$here/check.py" "$out/reports/servers/index.json"
echo "report: $out/reports/servers/index.html"
