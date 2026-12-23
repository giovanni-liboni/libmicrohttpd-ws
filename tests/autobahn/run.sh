#!/usr/bin/env bash
# Run the Autobahn|Testsuite fuzzing client against the example echo server.
#   tests/autobahn/run.sh [BUILD_DIR [tls]]   (needs Docker; report in BUILD_DIR/autobahn[-tls])
# With "tls" the server uses tests/tls/cert.pem (build with -DMHD_WS_HTTPS=ON) and
# the client connects with wss://.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
build=$(cd "${1:-$root/build}" && pwd)
mode=${2:-plain}
case "$mode" in
  plain) out="$build/autobahn"; scheme=ws; tls_args=() ;;
  tls) out="$build/autobahn-tls"; scheme=wss
       tls_args=("$root/tests/tls/cert.pem" "$root/tests/tls/key.pem") ;;
  *) echo "unknown mode: $mode" >&2; exit 2 ;;
esac
port=9001
image=crossbario/autobahn-testsuite:25.10.1@sha256:519915fb568b04c9383f70a1c405ae3ff44ab9e35835b085239c258b6fac3074

rm -rf "$out" && mkdir -p "$out"
# the example stops when stdin closes: hold a FIFO open, close it at exit
fifo=$(mktemp -u) && mkfifo "$fifo"
"$build/src/example/main" "$port" "$root/src/example/www" ${tls_args[@]+"${tls_args[@]}"} \
  < "$fifo" > "$out/server.log" 2>&1 &
server=$!
exec 3> "$fifo" && rm -f "$fifo"
trap 'exec 3>&-; wait $server 2>/dev/null || true' EXIT
sleep 1

if [ "$(uname)" = Linux ]; then
  net=--network=host; host=127.0.0.1
else
  net=--network=bridge; host=host.docker.internal   # Docker Desktop / OrbStack
fi
sed "s|ws://SERVER|$scheme://$host:$port|" "$here/fuzzingclient.json" > "$out/fuzzingclient.json"
docker run --rm "$net" -v "$out:/work" -w /work "$image" \
  wstest -m fuzzingclient -s /work/fuzzingclient.json > "$out/wstest.log" 2>&1 \
  || { tail -20 "$out/wstest.log"; exit 1; }

python3 "$here/check.py" "$out/reports/servers/index.json"
echo "report: $out/reports/servers/index.html"
