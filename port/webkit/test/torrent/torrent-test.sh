#!/usr/bin/env bash
# The torrent daemon (apps/torrent, TORRENT-PLAN.md phase 1) on the Mac:
#   port/webkit/test/torrent/torrent-test.sh          the tests
#   port/webkit/test/torrent/torrent-test.sh stress   the leak test (a few minutes)
# Builds parallax-torrent against libtorrent 2.0.16 for the Mac
# (mac-libtorrent.sh), then torrent-test.py runs two copies of it: one
# seeds a torrent made here, the other downloads it from that peer alone
# (no DHT, LSD, UPnP or trackers); client-test checks the browser's client
# for the API against them. The API ports are 9041 and up, as on the
# console: nothing else on the Mac may be using them.
# KEEP=1 keeps the work folder (logs, state), SANITIZE=1 builds with ASan
# and UBSan, DEBUG=1 logs every libtorrent alert.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../../.." && pwd)"
LT="${LIBTORRENT:-$("$here/mac-libtorrent.sh")}"
src="$root/port/webkit/apps/torrent"
work="$(mktemp -d)"
# KEEP=1: keep the work folder (the daemons' logs and state) to look at.
if [ -n "${KEEP:-}" ]; then echo "work folder: $work"; else trap 'rm -rf "$work"' EXIT; fi
bin="$work/parallax-torrent"
export PKG_CONFIG_PATH="$LT/lib/pkgconfig"
# SANITIZE=1: AddressSanitizer and UBSan on the daemon's own code.
san=()
[ -n "${SANITIZE:-}" ] && san=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
# shellcheck disable=SC2046
clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror "${san[@]}" $(pkg-config --cflags libtorrent-rasterbar) \
    -o "$bin" "$src/parallax-torrent.cpp" "$src/http.cpp" $(pkg-config --libs libtorrent-rasterbar)
# The browser's client for it (apps/common/ps5torrent.c), plain C.
cc -std=c11 -O1 -g -Wall -Wextra -Werror "${san[@]}" -o "$work/client-test" "$here/client-test.c" "$root/port/webkit/apps/common/ps5torrent.c"
python3 -I "$here/torrent-test.py" "$bin" "$work" "$@"
