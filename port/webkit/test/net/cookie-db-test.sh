#!/usr/bin/env bash
# Checks the libsoup cookie database patch (port/deps/patches/libsoup/0002:
# cookie changes queued and written in one transaction) on this Mac: unpacks
# libsoup with port/deps' patches, builds it natively, and runs
# cookiedb/cookie-db-test.c and libsoup's own cookies-test against it.
#
#   port/webkit/test/net/cookie-db-test.sh
#
# Needs the libsoup tarball port/deps/build.sh fetched, its meson
# (toolchain/wpe-deps/venv), ninja, and libsoup's dependencies from Homebrew
# (glib, sqlite, nghttp2, libpsl). Takes about a minute.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../../.." && pwd)"
TARBALL="$ROOT/toolchain/wpe-deps/dl/libsoup-3.8.1.tar.xz"
MESON="$ROOT/toolchain/wpe-deps/venv/bin/meson"
[ -f "$TARBALL" ] && [ -x "$MESON" ] || { echo "FAIL no libsoup tarball or meson: run port/deps/build.sh libsoup once"; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir "$work/src" "$work/data"
tar -xf "$TARBALL" -C "$work/src" --strip-components=1
for p in "$ROOT"/port/deps/patches/libsoup/*.patch; do patch -s -d "$work/src" -p1 < "$p"; done
"$MESON" setup "$work/build" "$work/src" --prefix="$work/inst" --buildtype=debugoptimized --wrap-mode=nodownload \
    -Dgssapi=disabled -Dntlm=disabled -Dbrotli=disabled -Dzstd=disabled -Dtls_check=false -Dintrospection=disabled \
    -Dvapi=disabled -Ddocs=disabled -Ddoc_tests=false -Dtests=true -Dautobahn=disabled -Dinstalled_tests=false \
    -Dsysprof=disabled -Dpkcs11_tests=disabled >"$work/setup.log" 2>&1 || { tail -20 "$work/setup.log"; echo "FAIL meson setup"; exit 1; }
ninja -C "$work/build" >"$work/build.log" 2>&1 || { grep -E "error|FAILED" "$work/build.log" | head -20; echo "FAIL build"; exit 1; }
"$MESON" install -C "$work/build" >/dev/null 2>&1
# shellcheck disable=SC2046
PKG_CONFIG_PATH="$work/inst/lib/pkgconfig" cc -std=c11 -O1 -Wall -Wextra -Werror -o "$work/test" "$HERE/cookiedb/cookie-db-test.c" \
    $(PKG_CONFIG_PATH="$work/inst/lib/pkgconfig" pkg-config --cflags --libs libsoup-3.0 sqlite3) -Wl,-rpath,"$work/inst/lib"
fails=0
"$work/test" "$work/data" || fails=1
if ( cd "$work/build" && ./tests/cookies-test >"$work/upstream.log" 2>&1 ); then
    echo "PASS libsoup's cookies-test ($(grep -c '^ok' "$work/upstream.log") cases)"
else
    echo "FAIL libsoup's cookies-test"; grep -E "^not ok|Bail" "$work/upstream.log" | head; fails=1
fi
[ "$fails" = 0 ] && echo "all passed" || { echo "failed"; exit 1; }
