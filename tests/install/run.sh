#!/usr/bin/env bash
# Check the install as a distribution would use it: libmicrohttpd installed as
# a shared library, mhd_ws built shared against it (tests run on that build),
# installed, then separate programs built with `pkg-config mhd_ws` and with
# CMake's find_package(mhd_ws). If BUILD_DIR has MHD_WS_HTTPS=ON, libmicrohttpd
# is built with HTTPS and the TLS tests and the consumers run over TLS too.
#   tests/install/run.sh [BUILD_DIR]   (BUILD_DIR: a configured build with the
#                                       bundled libmicrohttpd, whose source is reused)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
build=$(cd "${1:-$root/build}" && pwd)
out="$build/install-check"
mhd_src="$build/libmicrohttpd_build-prefix/src/libmicrohttpd_build"
[ -x "$mhd_src/configure" ] || { echo "build $build first (it downloads libmicrohttpd)" >&2; exit 2; }
rm -rf "$out" && mkdir -p "$out/mhd-build"
if grep -q '^MHD_WS_HTTPS:BOOL=ON' "$build/CMakeCache.txt"; then https=ON; else https=OFF; fi

# Nix's pkg-config wrapper (devbox) reads PKG_CONFIG_PATH_FOR_TARGET instead
add_pc_path () {
  export PKG_CONFIG_PATH="$1${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  if [ -n "${PKG_CONFIG_PATH_FOR_TARGET:-}" ]; then
    export PKG_CONFIG_PATH_FOR_TARGET="$1:$PKG_CONFIG_PATH_FOR_TARGET"
  fi
}

echo "== libmicrohttpd, shared, HTTPS $https, into $out/sys"
if [ $https = ON ]; then mhd_https=--enable-https; else mhd_https=--disable-https; fi
(cd "$out/mhd-build" && "$mhd_src/configure" -q --prefix="$out/sys" --enable-shared --disable-static \
   $mhd_https --disable-curl --disable-doc --disable-examples --disable-tools >/dev/null \
 && make -s -j4 >/dev/null 2>&1 && make -s install >/dev/null 2>&1)
add_pc_path "$out/sys/lib/pkgconfig"

echo "== mhd_ws, shared, against it; tests; install into $out/prefix"
cmake -S "$root" -B "$out/build" -DMHD_WS_USE_SYSTEM_MHD=ON -DBUILD_SHARED_LIBS=ON \
  -DMHD_WS_HTTPS=$https -DCMAKE_INSTALL_PREFIX="$out/prefix" >/dev/null
cmake --build "$out/build" -j >/dev/null
ctest --test-dir "$out/build" --output-on-failure | grep 'tests passed'
if [ $https = ON ] && ! ctest --test-dir "$out/build" -N | grep -q mhd_ws_tls; then
  echo "TLS test missing"; exit 1
fi
cmake --install "$out/build" >/dev/null

fail=0
lib=$(find "$out/prefix" \( -name libmhd_ws.so.1 -o -name libmhd_ws.1.dylib \) | head -1)
[ -n "$lib" ] || { echo "MISSING: shared libmhd_ws in $out/prefix"; exit 1; }
libdir=$(dirname "$lib")
for f in "$out/prefix/include/mhd_ws.h" "$lib" "$libdir/pkgconfig/mhd_ws.pc" \
         "$libdir/cmake/mhd_ws/mhd_wsConfig.cmake" "$libdir/cmake/mhd_ws/mhd_wsTargets.cmake"; do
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

# the consumers serve TLS when libmicrohttpd has it; stdin at EOF: each starts
# the daemon, then shuts down and exits at once
args=(0 "$root/src/example/www")
if [ $https = ON ]; then args+=("$root/tests/tls/cert.pem" "$root/tests/tls/key.pem"); fi
run_consumer () {
  if "$1" "${args[@]}" < /dev/null > "$1.log" 2>&1; then
    echo "$2: started and stopped cleanly ($(head -1 "$1.log" | grep -o '[a-z]*://localhost'))"
  else
    echo "$2 FAILED:"; cat "$1.log"; fail=1
  fi
}

echo "== a separate program, built with pkg-config mhd_ws only"
add_pc_path "$libdir/pkgconfig"
# shellcheck disable=SC2046
cc -Wall -Wextra -Werror -std=gnu11 "$root/src/example/main.c" $(pkg-config --cflags --libs mhd_ws) \
  -Wl,-rpath,"$libdir" -Wl,-rpath,"$out/sys/lib" -o "$out/consumer"
run_consumer "$out/consumer" "pkg-config consumer"

echo "== a separate CMake project, with find_package(mhd_ws) only"
mkdir -p "$out/cmake-consumer"
cat > "$out/cmake-consumer/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.16)
project(consumer C)
find_package(mhd_ws 1.0 REQUIRED)
add_executable(consumer "$root/src/example/main.c")
target_link_libraries(consumer PRIVATE mhd_ws::mhd_ws)
set_target_properties(consumer PROPERTIES BUILD_RPATH "$libdir;$out/sys/lib")
EOF
cmake -S "$out/cmake-consumer" -B "$out/cmake-consumer/build" -DCMAKE_PREFIX_PATH="$out/prefix" >/dev/null
cmake --build "$out/cmake-consumer/build" >/dev/null
run_consumer "$out/cmake-consumer/build/consumer" "find_package consumer"
exit $fail
