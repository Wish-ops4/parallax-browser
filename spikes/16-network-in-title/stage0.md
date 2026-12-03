# Spike 16 stage 0: results so far (2026-12-03, 13.60)

**Done: 0b (a first pass over a slow LAN) and 0a (the profile). Not done:
0c, 0d, and 0b's bulk test on a fast link. Decision: the spike is closed,
the NetworkProcess stays a payload** (*What this says about the gates* and
*0a* below).

Build `20261203-200147-b5228a3da9` (the RADV build with the fetch test),
PPSA99207, pages in the browser process, the start page shown.
Runs: `results/20261203-matrix-slow-lan.txt` (`BULK_MB=16 net-test.sh matrix 2`,
30 tests) and `results/20261203-busy-slow-lan.txt`
(`BULK_MB=16 MANY=300 net-test.sh busy https://www.theverge.com/tech 2`, 8
tests). No request failed in either. Tables: `net-test.sh summary <file>`.

## The link was the limit

The Mac and the console were 1.3-2.5 MB/s apart (a 64 MB file over ftpsrv:
2.5 MB/s to the console, 1.3 MB/s from it; the Mac serves itself at
5.8 GB/s). Every bulk run in every place ran at that speed: **MB/s compares
nothing here.** What compares the places is CPU per request and per MB, and
at this speed the CPU per MB is mostly the cost of waking up for a few KB.
The bulk test needs a wired link, or the bodies served on the console
itself (not written).

## Idle: the same requests in the three places (medians of 2)

| test | | payload | title, own thread | title, main loop |
|---|---|---|---|---|
| many: 500 × 2 KB, 6 at once, https | CPU per request | 0.295 ms | 0.200 ms | 0.215 ms |
| | requests/s | 350 | 378 | 286 |
| | per request, median / 95% | 13.6 / 41 ms | 10.1 / 26 ms | 11.7 / 64 ms |
| conn: 20 new https connections | CPU per request (the loop's thread) | 2.16 ms | 1.11 ms | 1.30 ms |
| | TLS handshake after the first, median | 8.7 ms | 7.4 ms | 14.2 ms |
| bulk, https, 16 MB | CPU per MB | 15.3 ms | 10.5 ms | 11.4 ms |
| bulk, https, 64 KB reads | CPU per MB | 16.2 ms | 9.4 ms | 11.8 ms |
| bulk, http | CPU per MB | 9.4 ms | 9.1 ms | 10.7 ms |

- **The title's CPUs do the same TLS and libsoup work with 1.3-1.5× less
  CPU** (per request 1.4-1.5×, per https MB 1.3-1.5×, per new connection
  1.7-2×). Plain http is the same in all three: that is socket reads.
- The payload's thread is switched out against its will far more often: 380
  to 460 involuntary context switches in the many test, against 45 to 55 in
  the title.
- **The amounts are small.** 0.3 ms per request is 60 ms of CPU for a page
  of 200 requests; the title would save 20 ms of it. Requests per second and
  the handshake times were the network's (7-9 ms each way), not the CPU's.
- 64 KB reads changed nothing at this link speed (the socket never held
  more than a few KB).
- The loop probe was never late in any idle run (latest by 8 ms, payload).

## A page loading: payload against the title's main loop (medians of 2)

The browser loads The Verge's tech page while the test runs.

| test | | payload | title, main loop |
|---|---|---|---|
| many: 300 × 2 KB, 6 at once, https | requests/s | 425 | 131 |
| | per request, median / 95% | 9.7 / 33 ms | 11.6 / 351 ms |
| | longest wait for a read | 14 ms | 202 ms |
| bulk, http, 16 MB | MB/s (the link's) | 2.0 | 1.7 |
| | longest wait for a read | 480 ms | 473 ms |
| loop probe (10 ms timer) | 20 ms or more late / the latest | 0 / 7 ms | 13 to 17 / 346 ms |

- **On the main loop the small requests ran 3.2× slower** than in the
  payload, and one in twenty took 0.35 s. The title's stall log has the
  cause in the same seconds: `the main loop was blocked for 265 ms`, `294 ms`
  (the page's scripts, style and layout).
- **The payload did not notice the page**: 425 requests/s against 350 idle.
- The bulk test shows nothing either way at 2 MB/s: the link is slower than
  the stalls. On a fast link a 0.3 s stall is 0.3 s of nothing read.
- CPU per request on the main loop (6.8 ms) is the page's work, which the
  thread's clock can't tell from the test's.

## What this says about the gates

- **Idle gate (1.15× less CPU in the title): passes**, at 1.3-1.5×, on two
  runs each.
- **Busy gate (the main loop loses less to a loading page than it gained):
  fails.** The gain is a third of a small CPU cost; the loss is two thirds
  of the requests per second and a 0.35 s tail, exactly while a page loads.
- So the README's third case: the title's CPUs help a little, its main loop
  is the wrong place. A NetworkProcess started in the title the way the
  WebProcess was (stage 1 as planned) would make loading slower.
- 0a (below) settles the first gate too: the main thread is busy for a
  tenth of one load out of eight, and less in the others.

## 0a: the NetworkProcess payload's profile

`PS5WK_PROFILE=1` in `child.env`, the same build, pages in the browser
process, each page loaded cold (the webpage cache cleared first) and then
warm; "load" is from the open to WebKit's load finished in the title's log,
±1 s against the profile's 1 s windows. One run each. Each load replaced
the page before it (the driver's `about:blank` between loads was refused by
`/open`, which was only noticed afterwards), so the YouTube video was still
playing until the Wikipedia page replaced it, and in 0b's busy run the
page was already shown from the second test on (a reload).
`results/20261203-profile-cpu.txt`, `results/20261203-profile-wall.txt`.

| load | load time | main thread CPU in the load | share of the load |
|---|---|---|---|
| The Verge /tech, cold | 7.1 s | 782 ms | 11% |
| The Verge /tech, warm | 1.7 s | 42 ms | 2% |
| BBC News, cold | 1.4 s | 76 ms | 6% |
| BBC News, warm | 0.7 s | 0 ms | 0% |
| YouTube watch page, cold | 3.8 s | 351 ms | 9% |
| YouTube watch page, warm | 2.9 s | 122 ms | 4% |
| Wikipedia, PlayStation 5, cold | 2.0 s | 90 ms | 5% |
| Wikipedia, PlayStation 5, warm | 0.9 s | 7 ms | 1% |

- **The NetworkProcess is not short of CPU.** The whole process used 14.8 s
  of CPU in 189 s (0.08 cores); its busiest second was 0.58 cores, the main
  thread's 0.25. With a video playing the main thread sits at 0.12 cores.
  A CPU that does this work 1.3-1.5× cheaper would not be noticed.
- **Where the main thread's CPU went in the one load that reached the
  gate** (The Verge cold, 821 ms sampled): 78% in
  `soup_cookie_jar_db_changed` → `sqlite3_exec`, called from
  `process_set_cookie_header` as HTTP/2 responses arrive. Reads
  (`NetworkDataTaskSoup::readCallback`) were 7%.
- **By wall time it is far worse** (`PS5WK_PROFILE=wall`, a second run, the
  main thread only; this mode slows the process a little):

  | load | main thread, sampled | in the cookie database write |
  |---|---|---|
  | The Verge /tech, cold (7.7 s) | 7.63 s | 4.73 s (62%) |
  | The Verge /tech, warm (1.7 s) | 2.87 s | 0.40 s |
  | YouTube watch page, cold (3.8 s) | 4.77 s | 0.14 s |

  libsoup's `SoupCookieJarDB` runs a DELETE and an INSERT, each its own
  SQLite transaction (journal opened, written, synced, deleted:
  `unixOpen`, `writeJournalHdr`, `pager_end_transaction`, `fchown`), on the
  NetworkProcess's main thread for every cookie a response sets. While it
  waits for the disk no socket is read, for any tab. The same shape as the
  HSTS writes fixed on 2026-11-01 (`libsoup/0001-hsts-db-write-only-real-policy-changes.patch`).
  Nothing was changed here; it depends on the site (many `Set-Cookie`
  headers), and it is one run.
- The `Storage` and `persistent` threads' bursts (0.2-0.36 cores for 7 s
  before each cold load) are the cache being cleared for the test.

## The cookie writes, fixed (2026-12-03, later the same day)

Deps patch `port/deps/patches/libsoup/0002-cookie-jar-db-batch-writes.patch`:
`SoupCookieJarDB` queues the DELETE and INSERT of each changed cookie and
writes them in order in one transaction, 1 s after the first of them, at
once when 512 are waiting, when the jar is finalized, and when a payload
exits (`soup_cookie_jar_db_ps5_flush_all()`, called by ps5wk-child before
`_exit`). The jar in memory is always current, so what is sent to sites is
unchanged. A NetworkProcess killed without notice loses at most the last
second of cookie changes. If a statement rolls the transaction back (the
database full), the batch is written again one by one as upstream did.

Same pages, same profiles, one run each (`results/20261203-profile-after-cookie-patch.txt`):

| The Verge /tech, cold | before | after |
|---|---|---|
| main thread, wall time in the cookie database | 4.73 s | 0.05 s |
| main thread, CPU in the cookie database | about 0.64 s | 0.01 s |
| main thread CPU in the load | 782 ms | 319 ms |
| load time, CPU profile on | 7.1 s | 2.6 s |
| load time, wall profile on | 7.7 s | 4.0 s |
| load time, no profiler | not measured | 3.8, 1.3, 1.5 s |

YouTube (few cookies) is unchanged: 3.8 s before, 4.0 and 4.2 s after.
Load times of a live site vary from run to run and "before" has two runs,
both under a profiler: the time in the cookie database is the solid
number, the load time is an indication. `cookies.sqlite` was still written
during the runs (its time on the console moved), and no commit failed in
the title's log.

Checked on the Mac by `port/webkit/test/net/cookie-db-test.sh` (the patched
libsoup built natively: delayed write, full queue, order of delete and
add, finalize, flush_all, a context of its own; libsoup's own cookies-test,
33 cases, passes).

## Next (outside this spike)

1. The payload's threads being switched out (380-460 involuntary context
   switches against 45-55 in the title, in 0b's many test): the affinity
   work, measured with `net-test.sh matrix`.
2. The bulk test on a fast link, when the above needs it.
