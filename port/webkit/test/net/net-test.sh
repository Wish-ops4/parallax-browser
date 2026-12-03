#!/usr/bin/env bash
# The network fetch test of a development build (apps/common/nettest.c; the
# title's POST /debug/net-test), driven from the Mac through the link server.
# For spikes/16-network-in-title: the same libsoup requests in a payload
# (where the NetworkProcess runs now), on a thread of the title, and on the
# title's main loop (where a NetworkProcess in the title would run).
#
#   net-test.sh serve                    the bodies, from this Mac: http on
#                                        8782 and https on 8783 (net-serve.py);
#                                        leave it running in another terminal
#   net-test.sh run key=value ...        one test in the running browser
#   net-test.sh matrix [rounds]          every test below in the three places,
#                                        rounds times (default 3), in turn, so
#                                        that drift lands on all three
#   net-test.sh busy <page> [rounds]     the bulk and many tests in a payload
#                                        and on the main loop while the browser
#                                        loads <page> (a heavy one) each time
#   net-test.sh lines                    the last test's lines again
#   net-test.sh summary <file>           a table from a saved matrix or busy run
#   net-test.sh selftest                 nettest.c on this Mac against
#                                        net-serve.py (needs libsoup 3)
#
# Keys: nettest.c's (url mode count parallel perhost read prio http1 insecure
# timeout tick), and proc=title|payload, thread=new|main.
# Needs the browser running (a development build), PS5_HOST and PS5_PIN
# (env.local.sh). MAC_HOST: this Mac's address as the console sees it
# (default: PS5WK_LOG_HOST). BULK_MB (default 512), MANY (default 500).
# Save a matrix with: net-test.sh matrix | tee spikes/16-network-in-title/results/<date>-matrix.txt
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../../.." && pwd)"
. "$ROOT/env.sh" >/dev/null
URL="http://$PS5_HOST:9040"
PIN=(--data-urlencode "pin=${PS5_PIN:-}")
MAC_HOST="${MAC_HOST:-${PS5WK_LOG_HOST:-}}"
HTTP_PORT="${HTTP_PORT:-8782}"
HTTPS_PORT="${HTTPS_PORT:-8783}"
BULK_MB="${BULK_MB:-512}"
MANY="${MANY:-500}"

lines() {
    curl -s -m 15 -G "$URL/debug/net-test" "${PIN[@]}" | python3 -I -c '
import json, sys
d = json.load(sys.stdin)
for line in d["lines"]:
    print(line)
print("(still running)" if d["running"] else "(ended)")'
}

run() {
    local args=()
    for a in "$@"; do args+=(--data-urlencode "$a"); done
    echo "== $*"
    # A refused request (a wrong PIN, a test still running) is not polled
    # for: ten wrong PINs lock this address out for a minute.
    local reply
    reply="$(curl -s -m 15 -X POST "$URL/debug/net-test" "${PIN[@]}" ${args[@]+"${args[@]}"})"
    echo "$reply"
    grep -q '"ok":true' <<<"$reply" || { echo "not started" >&2; return 1; }
    for _ in $(seq 400); do
        sleep 1
        curl -s -m 10 -G "$URL/debug/net-test" "${PIN[@]}" 2>/dev/null | grep -q '"running":false' && break
    done
    lines
}

need_mac() {
    [ -n "$MAC_HOST" ] || { echo "MAC_HOST is not set (this Mac's address on the LAN)" >&2; exit 1; }
    curl -s -m 3 -o /dev/null "http://$MAC_HOST:$HTTP_PORT/small/1" || { echo "no server on $MAC_HOST:$HTTP_PORT: run 'net-test.sh serve' in another terminal" >&2; exit 1; }
}

# The three places, as proc= and thread=.
PLACES=("proc=payload" "proc=title thread=new" "proc=title thread=main")

matrix() {
    local rounds="${1:-3}"
    need_mac
    local http="http://$MAC_HOST:$HTTP_PORT" https="https://$MAC_HOST:$HTTPS_PORT"
    for round in $(seq "$rounds"); do
        echo "==== round $round of $rounds"
        for place in "${PLACES[@]}"; do
            # shellcheck disable=SC2086
            {
                run $place mode=bulk "url=$http/bulk/$BULK_MB" count=2                          # plain reads: the loop and the sockets
                run $place mode=bulk "url=$https/bulk/$BULK_MB" count=2 insecure=1               # with TLS: decryption on the loop's thread
                run $place mode=bulk "url=$https/bulk/$BULK_MB" count=2 insecure=1 read=64       # what larger reads would give
                run $place mode=many "url=$https/small/2048" "count=$MANY" parallel=6 insecure=1 # the cost of a request
                run $place mode=conn "url=$https/small/2048" count=20 insecure=1                 # the cost of a connection
            }
        done
    done
}

busy() {
    local page="${1:?a page address}" rounds="${2:-3}"
    need_mac
    local http="http://$MAC_HOST:$HTTP_PORT" https="https://$MAC_HOST:$HTTPS_PORT"
    for round in $(seq "$rounds"); do
        echo "==== round $round of $rounds, while loading $page"
        for place in "proc=payload" "proc=title thread=main"; do
            for test in "mode=bulk url=$http/bulk/$BULK_MB count=2" "mode=many url=$https/small/2048 count=$MANY parallel=6 insecure=1"; do
                curl -s -m 10 -X POST "$URL/open" "${PIN[@]}" --data-urlencode "url=file:///data/ps5webkit/start.html" >/dev/null
                sleep 3
                # A payload takes 1-3 s to start: the page is opened when the test's first line is there.
                # shellcheck disable=SC2086
                ( run $place $test ) &
                local runner=$!
                for _ in $(seq 20); do
                    curl -s -m 5 -G "$URL/debug/net-test" "${PIN[@]}" 2>/dev/null | grep -q 'start: mode' && break
                    sleep 0.3
                done
                curl -s -m 10 -X POST "$URL/open" "${PIN[@]}" --data-urlencode "url=$page" >/dev/null
                wait "$runner"
            done
        done
    done
}

summary() {
    python3 -I - "$1" <<'EOF'
import re, statistics, sys
rows, key = {}, None
for line in open(sys.argv[1], errors="replace"):
    m = re.match(r"== (.*)", line)
    if m:
        words = m.group(1).split()
        place = " ".join(w for w in words if w.startswith(("proc=", "thread=")))
        test = " ".join(re.sub(r"url=\S*?(/(bulk|small)/\d+)$", r"\1", w) for w in words
                        if not w.startswith(("proc=", "thread=", "insecure=", "count=")))
        if "url=https" in m.group(1):
            test += " tls"
        key = (test, place)
        continue
    if key is None or "[nettest]" not in line or " end: " not in line:
        continue
    row = rows.setdefault(key, {})
    for name, pattern in (("MB/s", r": ([\d.]+) MB/s,"), ("req/s", r", ([\d.]+) requests/s"), ("failed", r"\((\d+) failed"),
                          ("req ms", r"per request: median ([\d.]+) ms"), ("req 95%", r"per request: median [\d.]+ ms, 95% ([\d.]+)"),
                          ("TLS ms", r"after it median ([\d.]+) ms"), ("cpu ms/MB", r"\(([\d.]+) ms per MB"),
                          ("cpu ms/req", r"ms per MB, ([\d.]+) ms per request"), ("late ticks", r"ticks, (\d+) of them"),
                          ("latest ms", r"the latest by ([\d.]+) ms"), ("read wait ms", r"longest wait for a read ([\d.]+) ms")):
        found = re.search(pattern, line)
        if found:
            row.setdefault(name, []).append(float(found.group(1)))
names = ["MB/s", "req/s", "req ms", "req 95%", "TLS ms", "cpu ms/MB", "cpu ms/req", "late ticks", "latest ms", "read wait ms", "failed"]
print("| test | place | runs | " + " | ".join(names) + " |")
print("|---|---|---|" + "---|" * len(names))
for (test, place), row in sorted(rows.items()):
    runs = max(len(v) for v in row.values())
    cells = []
    for name in names:
        v = row.get(name)
        worst = name in ("failed", "late ticks", "latest ms", "read wait ms")
        cells.append("" if not v else f"{max(v):g}" if worst else f"{statistics.median(v):g}")
    print(f"| {test} | {place} | {runs} | " + " | ".join(cells) + " |")
print()
print("Medians over the runs; failed, late ticks, latest ms and read wait ms are the worst run's.")
EOF
}

selftest() {
    pkg-config --exists libsoup-3.0 || { echo "FAIL libsoup 3 isn't installed (brew install libsoup)"; exit 1; }
    local work server1 server2
    work="$(mktemp -d)"
    cc -std=c11 -O2 -Wall -Wextra -Werror -DPS5WK_DEBUG_BUILD=1 -I "$ROOT/port/webkit/apps/common" -o "$work/drive" \
        "$HERE/nettest/nettest-drive.c" "$ROOT/port/webkit/apps/common/nettest.c" $(pkg-config --cflags --libs libsoup-3.0)
    python3 "$HERE/net-serve.py" --bind 127.0.0.1 --port 18782 >/dev/null 2>&1 & server1=$!
    python3 "$HERE/net-serve.py" --bind 127.0.0.1 --port 18783 --tls >/dev/null 2>&1 & server2=$!
    # shellcheck disable=SC2064
    trap "kill $server1 $server2 2>/dev/null; rm -rf '$work'" EXIT
    for _ in $(seq 50); do curl -s -o /dev/null http://127.0.0.1:18782/small/1 && curl -sk -o /dev/null https://127.0.0.1:18783/small/1 && break; sleep 0.1; done
    local fails=0
    check() { # name, the exit status wanted, a text its lines must have, the drive's arguments
        local name="$1" want="$2" text="$3" got=0; shift 3
        "$work/drive" "$@" >"$work/out.txt" 2>&1 || got=$?
        if [ "$got" = "$want" ] && grep -q -- "$text" "$work/out.txt"; then echo "PASS $name"; else echo "FAIL $name (exit $got)"; cat "$work/out.txt"; fails=$((fails + 1)); fi
    }
    check "bulk over http" 0 "2 requests (0 failed), 128.0 MB" 'url=http://127.0.0.1:18782/bulk/64&count=2'
    check "bulk over https, 64 KB reads, on the main context" 0 "shared with all it does" 'url=https://127.0.0.1:18783/bulk/64&count=2&insecure=1&read=64' main
    check "many" 0 "300 requests (0 failed)" 'url=https://127.0.0.1:18783/small/2048&mode=many&count=300&insecure=1'
    check "conn makes a connection per request" 0 "10 new connections" 'url=https://127.0.0.1:18783/small/2048&mode=conn&count=10&insecure=1'
    check "a certificate nobody signed is refused" 1 "3 failed" 'url=https://127.0.0.1:18783/small/2048&mode=conn&count=3'
    check "out of time" 1 "out of time" 'url=http://127.0.0.1:18782/bulk/65536&count=1&timeout=1'
    check "a 404 fails" 1 "the server answered 404" 'url=http://127.0.0.1:18782/nothing&count=1'
    check "not an http address" 1 "not started" 'url=ftp://127.0.0.1/x'
    "$work/drive" 'url=http://127.0.0.1:18782/bulk/8&count=1' >"$work/m.txt"; { echo "== proc=payload mode=bulk url=http://x/bulk/8 count=1"; cat "$work/m.txt"; } >"$work/saved.txt"
    if summary "$work/saved.txt" | grep -q '| mode=bulk /bulk/8 | proc=payload | 1 |'; then echo "PASS summary"; else echo "FAIL summary"; summary "$work/saved.txt"; fails=$((fails + 1)); fi
    [ "$fails" = 0 ] && echo "all passed" || { echo "$fails failed"; exit 1; }
}

case "${1:-}" in
    serve)
        python3 "$HERE/net-serve.py" --port "$HTTP_PORT" &
        trap 'kill %1 2>/dev/null' EXIT
        python3 "$HERE/net-serve.py" --port "$HTTPS_PORT" --tls
        ;;
    run) shift; run "$@" ;;
    matrix) shift; matrix "$@" ;;
    busy) shift; busy "$@" ;;
    lines) lines ;;
    summary) shift; summary "${1:?a saved run}" ;;
    selftest) selftest ;;
    *) sed -n '2,28p' "$0"; exit 1 ;;
esac
