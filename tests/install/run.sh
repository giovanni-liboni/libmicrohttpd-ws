#!/usr/bin/env bash
# Check the install as a distribution would use it: libmicrohttpd installed as
# a shared library, mhd_ws built shared against it (tests run on that build),
# installed, then a separate program built with only `pkg-config mhd_ws`.
#   tests/install/run.sh [BUILD_DIR]   (BUILD_DIR: a configured default build,
#                                       whose libmicrohttpd source is reused)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
build=$(cd "${1:-$root/build}" && pwd)
out="$build/install-check"
mhd_src="$build/libmicrohttpd_build-prefix/src/libmicrohttpd_build"
[ -x "$mhd_src/configure" ] || { echo "build $build first (it downloads libmicrohttpd)" >&2; exit 2; }
rm -rf "$out" && mkdir -p "$out/mhd-build"

# Nix's pkg-config wrapper (devbox) reads PKG_CONFIG_PATH_FOR_TARGET instead
add_pc_path () {
  export PKG_CONFIG_PATH="$1${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  if [ -n "${PKG_CONFIG_PATH_FOR_TARGET:-}" ]; then
    export PKG_CONFIG_PATH_FOR_TARGET="$1:$PKG_CONFIG_PATH_FOR_TARGET"
  fi
}

echo "== libmicrohttpd, shared, into $out/sys"
(cd "$out/mhd-build" && "$mhd_src/configure" -q --prefix="$out/sys" --enable-shared --disable-static \
   --disable-https --disable-curl --disable-doc --disable-examples --disable-tools >/dev/null \
 && make -s -j4 >/dev/null 2>&1 && make -s install >/dev/null 2>&1)
add_pc_path "$out/sys/lib/pkgconfig"

echo "== mhd_ws, shared, against it; tests; install into $out/prefix"
cmake -S "$root" -B "$out/build" -DMHD_WS_USE_SYSTEM_MHD=ON -DBUILD_SHARED_LIBS=ON \
  -DCMAKE_INSTALL_PREFIX="$out/prefix" >/dev/null
cmake --build "$out/build" -j >/dev/null
ctest --test-dir "$out/build" --output-on-failure | grep 'tests passed'
cmake --install "$out/build" >/dev/null

fail=0
lib=$(find "$out/prefix" \( -name libmhd_ws.so.1 -o -name libmhd_ws.1.dylib \) | head -1)
[ -n "$lib" ] || { echo "MISSING: shared libmhd_ws in $out/prefix"; exit 1; }
for f in "$out/prefix/include/mhd_ws.h" "$lib" "$(dirname "$lib")/pkgconfig/mhd_ws.pc"; do
  [ -f "$f" ] && echo "installed: ${f#$out/prefix/}" || { echo "MISSING: $f"; fail=1; }
done

# exported symbols: exactly the public API (no internals such as mhd_ws_sha1)
if [ "$(uname)" = Darwin ]; then nmflags=(-gU); else nmflags=(-D --defined-only); fi
exported=$(nm "${nmflags[@]}" "$lib" | awk '{print $NF}' | sed 's/^_//' | sort)
expected=$(grep -A1 '^MHD_WS_API' "$root/include/mhd_ws.h" | grep -o '^mhd_ws_[a-z_]*' | sort)
if [ "$exported" = "$expected" ]; then
  echo "exports: $(echo "$exported" | wc -l | tr -d ' ') public functions, nothing else"
else
  echo "EXPORTS DIFFER:"; diff <(echo "$expected") <(echo "$exported") || true; fail=1
fi

echo "== a separate program, built with pkg-config mhd_ws only"
add_pc_path "$(dirname "$lib")/pkgconfig"
# shellcheck disable=SC2046
cc -Wall -Wextra -Werror -std=gnu11 "$root/src/example/main.c" $(pkg-config --cflags --libs mhd_ws) \
  -Wl,-rpath,"$(dirname "$lib")" -Wl,-rpath,"$out/sys/lib" -o "$out/consumer"
# stdin at EOF: it starts the daemon, then shuts down and exits at once
if "$out/consumer" 0 "$root/src/example/www" < /dev/null > "$out/consumer.log" 2>&1; then
  echo "consumer: started and stopped cleanly ($(head -1 "$out/consumer.log" | cut -c1-40)...)"
else
  echo "CONSUMER FAILED:"; cat "$out/consumer.log"; fail=1
fi
exit $fail
