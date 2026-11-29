#!/usr/bin/env bash
# libtorrent-rasterbar 2.0.16 for the Mac tests, built with the options
# port/deps/build.sh uses for the PS5 (OpenSSL, DHT, encryption; no logging,
# no I2P), against the Boost 1.84 headers that build.sh puts in the sysroot
# (port/deps/build.sh boost). Built once into
# toolchain/mac-libtorrent-2.0.16 (static); prints that folder.
#   port/webkit/test/torrent/mac-libtorrent.sh
# OPENSSL_ROOT: Homebrew's openssl@3 by default.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../../.." && pwd)"
tarball="$root/toolchain/wpe-deps/dl/libtorrent-rasterbar-2.0.16.tar.gz"
url=https://github.com/arvidn/libtorrent/releases/download/v2.0.16/libtorrent-rasterbar-2.0.16.tar.gz
sha=8463b8d786141c3923dbf54ab34e5c3312af9913b591239cb0e30f66ead34b9b
boost="$root/toolchain/wpe-sysroot/include/boost"
prefix="$root/toolchain/mac-libtorrent-2.0.16"
if [ -f "$prefix/lib/libtorrent-rasterbar.a" ] && [ -d "$prefix/include/boost" ]; then
    echo "$prefix"
    exit 0
fi
[ -f "$boost/version.hpp" ] || { echo "mac-libtorrent: no Boost headers at $boost (port/deps/build.sh boost)" >&2; exit 1; }
openssl="${OPENSSL_ROOT:-$(brew --prefix openssl@3 2>/dev/null || echo /opt/homebrew/opt/openssl@3)}"
[ -f "$openssl/include/openssl/evp.h" ] || { echo "mac-libtorrent: no OpenSSL at $openssl (brew install openssl@3)" >&2; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
if [ ! -s "$tarball" ]; then
    mkdir -p "$(dirname "$tarball")"
    curl -sSfL -o "$tarball.part" "$url" && mv "$tarball.part" "$tarball"
fi
echo "$sha  $tarball" | shasum -a 256 -c - >/dev/null || { echo "mac-libtorrent: $tarball: wrong sha256" >&2; exit 1; }
mkdir -p "$work/src" "$prefix/include"
tar -xzf "$tarball" -C "$work/src" --strip-components=1
# Only Boost goes in from the sysroot: its other headers are the PS5's.
rm -rf "$prefix/include/boost"
cp -R "$boost" "$prefix/include/boost"
echo "mac-libtorrent: building $prefix" >&2
cmake -G Ninja -S "$work/src" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=OFF -DCMAKE_CXX_STANDARD=17 -DCMAKE_CXX_EXTENSIONS=OFF \
    -Dbuild_tests=OFF -Dbuild_examples=OFF -Dbuild_tools=OFF -Dpython-bindings=OFF \
    -Ddht=ON -Dencryption=ON -Dextensions=ON -Dexceptions=ON \
    -Dlogging=OFF -Di2p=OFF -Ddeprecated-functions=OFF -Dmutable-torrents=OFF -Dstreaming=ON \
    -DBoost_INCLUDE_DIR="$prefix/include" -DBoost_NO_BOOST_CMAKE=ON -DBoost_NO_SYSTEM_PATHS=ON \
    -DOPENSSL_ROOT_DIR="$openssl" -DOPENSSL_USE_STATIC_LIBS=ON \
    -DCMAKE_CXX_FLAGS="-DNDEBUG -w" >"$work/configure.log" 2>&1 || { tail -30 "$work/configure.log" >&2; exit 1; }
grep -q 'TORRENT_USE_OPENSSL' "$work/build/build.ninja" || { echo "mac-libtorrent: built without OpenSSL" >&2; exit 1; }
ninja -C "$work/build" install >"$work/build.log" 2>&1 || { tail -20 "$work/build.log" >&2; exit 1; }
echo "$prefix"
