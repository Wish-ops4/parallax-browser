# Spike 16: the NetworkProcess inside the title

**Status (2026-12-03): closed after stage 0 ([stage0.md](stage0.md)). The
answer is no: the NetworkProcess stays a payload.** On the title's main loop
small requests ran 3.2× slower than in the payload while a page loaded; the
title's CPUs would save about a third of a CPU cost that is small anyway
(the NetworkProcess's main thread used 0-11% of a core during loads). Stages
1 and 2 below were not started; 0c and 0d were not run, so question 2 has
only the 2026-11 measurements. What the profile did find is a cost in the
payload itself: libsoup's cookie jar writes SQLite on the main thread for
every `Set-Cookie` (4.7 s of a 7.6 s cold load of The Verge; fixed the same
day by deps patch `libsoup/0002`, see stage0.md). That, and the
fetch test (`test/net/net-test.sh`, development builds), carry over to the
work on a faster NetworkProcess where it is.

**Questions:**

1. Would the network be faster if WebKit's NetworkProcess ran in the browser
   title instead of as an elfldr payload?
2. Could the browser then do without elfldr for its core (loading pages)?

The two are separate. The first is about CPUs and the main loop. The second
is about what a title may not do with files.

## What is already known

- **The pattern exists.** The GPU side (patch 0081) and the first WebProcess
  (0133, Spike 14) run in the title: WebKit's process object is made on the
  title's main run loop and talks over an ordinary IPC socket pair. A
  NetworkProcess would start the same way (`wpeProcessManagerPS5Launch`
  already branches for the in-title WebProcess).
- **libsoup and TLS work in a title.** hlsdemux2 downloads there since
  Spike 14 stage 3, with `ps5shim.c`'s `SO_NBIO` fix for non-blocking
  sockets. The title calls `g_io_openssl_load` already.
- **What the launch costs now:** the NetworkProcess payload is connected
  about 1.2 s after it is asked for (`logs/title-20261124-194024.log`:
  146 MB sent to elfldr in 363 ms, IPC fd passed at 1190 ms), while the
  in-title WebProcess starts beside it (1451 ms).
- **What it uses now:** 18-19 threads, 173 MB resident (peak 257), libpas
  229 MB committed, in the payload's 8 GB of flexible memory. In the title
  this comes out of direct memory, which video and WebGPU already fill to
  1-1.9 GB.
- **CPUs:** a payload gets CPUs 9, 11, 13, 14, 15, of which one physical core
  (14/15) runs freely while a title does (Spike 14). Since the first
  WebProcess moved to the title, the NetworkProcess shares that core with
  later WebProcess payloads only. Nobody has measured what it does there.
- **The only profile of it is old** (2026-10-31, pages in a payload): 1.8 s
  of main-thread CPU in a 9.5 s load of The Verge, 26% of it HSTS writes,
  since patched (`libsoup/0001-hsts-db-write-only-real-policy-changes`).
- **Listed as "not changed, worth measuring first"** in the port README
  (*Networking*): 8 KB per read (`gDefaultReadBufferSize`), a new `SSL_CTX`
  per connection, the WebProcess's own libsoup for HLS.

### What a title may not do (measured; re-check in 0c)

| Limit | Measured | What of the NetworkProcess it hits |
|---|---|---|
| The title's own file writes are held back after about 1.3 GB, or about 19,000 small `write()` calls: down to 0.6-2 MB/s, and the browser's saves then wait up to 5.8 s on the main loop | 2026-11-26 (port README, *The title's own file writes are held back*) | the HTTP cache, cookies, HSTS, IndexedDB, local storage, downloads, OPFS (patch 0160 sends a page's OPFS writes to the NetworkProcess because it is a payload) |
| A title can't list a folder (`opendir` EPERM, `sceKernelGetdents` EINVAL) | 2026-11-15 | cache eviction and size, clearing website data, IndexedDB's list of origins, OPFS `entries()`; Settings' Storage card is counted by the NetworkProcess today |
| No `statfs`/`statvfs` in the title's libraries | port README, *Storage* | the storage quota, the downloads' free space (`datafree-<pid>`) |

### What WebKit needs (from the code, not tried)

- **One main thread.** libsoup, the loaders and the cache's completions run
  on the NetworkProcess's main run loop. In the title that is the loop of the
  UI, the GPU side and the page's main thread. Stage 3 of Spike 14 measured
  page tasks of 0.3-1.2 s on it; no socket is read meanwhile, for any tab,
  video or download. Today the payload reads while the page works.
- **Main-thread synchronous loads deadlock.** `PerformSynchronousLoad` (a
  page's synchronous XHR) has the page wait on the main thread for a reply
  that libsoup must produce on that thread. `CookiesForDOM`
  (`document.cookie`) and the other synchronous cookie and blob messages
  need no network: 0133's marking (`ps5MarkUIProcessSide`) on the
  NetworkProcess's side of the connection would let them through.
- **Process-wide state:** `setPlatformStrategies` keeps the first caller's
  (the NetworkProcess starts first, and its loader strategy is null);
  `MemoryPressureHandler`'s low-memory handler (each process sets its own);
  the process type (0133 makes the whole title `WebContent`);
  `NetworkProcess::singleton()` itself is fine, there is one.
- **The exits:** `stopRunLoopIfNecessary`, the `_exit` after a closed
  connection (`AuxiliaryProcess::didClose` is already guarded for the
  in-title WebProcess).

## Out of scope

- Kernel or scheduler changes (lifting the write limit, widening a payload's
  CPU mask), as in Spike 14.
- The download service, the updater, the ad blocker's compile, the relaunch
  helper and torrents: payloads, and they stay payloads here.
- Making the network faster by other means. Stage 0 will say where its time
  goes; acting on that (larger reads, a shared `SSL_CTX`, thread placement)
  is its own work, and pays in a payload too.

## Stage 0: is it worth it? (about 1 day, no WebKit change)

Needs a development build with the fetch test (below), the Mac on the
console's LAN, and the console lock.

### 0a. Where the NetworkProcess's time goes now

With pages in the browser process (the default), profile the NetworkProcess
payload over cold and warm loads of three or four heavy pages (The Verge,
YouTube watch page, a news front page, a long feed):

- `PS5WK_PROFILE=1` in `/data/ps5webkit/child.env` (`apps/common/profiler.c`;
  every thread, by CPU time), files in `/data/ps5webkit/prof/network*-<pid>.prof`,
  summed up by `test/prof/prof.py`. Then one run with `PS5WK_PROFILE=wall`
  (the main thread: what it waits on).
- Record per load: the main thread's CPU seconds and its share of the load
  time; the top functions (reads, TLS, cache, IPC, SQLite); the pool threads'
  CPU (TLS handshakes, DNS); and the load time itself.

**What it decides:** if the main thread is busy for well under a tenth of a
load, no place it could run would make loads visibly faster, and the answer
to question 1 is no whatever 0b says. If it is busy for more, the top
functions say whether that is CPU a faster core would shorten (0b) or
work to remove.

### 0b. The same requests in the three places

`port/webkit/test/net/net-test.sh` (the fetch test, below):

    port/webkit/test/net/net-test.sh serve                        # terminal 1, on the Mac
    port/webkit/test/net/net-test.sh matrix | tee spikes/16-network-in-title/results/$(date +%Y%m%d)-matrix.txt
    port/webkit/test/net/net-test.sh summary spikes/16-network-in-title/results/<that file>

The matrix runs, three rounds in turn, in **a payload**, on **a thread of
the title** and on **the title's main loop**, with the browser showing the
start page:

| test | what it shows |
|---|---|
| bulk, http, 512 MB twice | the loop and the socket reads alone: MB/s, CPU ms per MB |
| bulk, https | with TLS records decrypted on the loop's thread |
| bulk, https, 64 KB reads | what larger reads would give, in each place |
| many: 500 requests of 2 KB, 6 at once | the cost of a request on kept connections |
| conn: 20 new connections | TCP and TLS handshake times (pool threads) |

Then the case that matters for the title's main loop, a page working on it:

    port/webkit/test/net/net-test.sh busy https://www.theverge.com/tech | tee spikes/16-network-in-title/results/$(date +%Y%m%d)-busy.txt

It runs the bulk and the many test in a payload and on the main loop while
the browser loads that page. Read the loop probe ("N of them 20 ms or more
late, the latest by M ms"), the longest wait for a read, and the MB/s and
requests/s against the idle matrix.

Things to know when reading the numbers:

- The LAN caps MB/s (gigabit: about 110 MB/s). **CPU ms per MB and per
  request are the numbers that compare places**; MB/s compares them only
  when it is below the LAN's limit. Note the link speed with the results.
- On the main loop "this thread" CPU includes everything else the loop did.
  Use the title-thread run for the cost of the test itself.
- net-serve.py speaks HTTP/1.1 only. For HTTP/2, run `mode=many` against a
  real site (`net-test.sh run proc=... mode=many url=https://... count=200`),
  five times per place, and take medians: the internet's noise is in those.
- TLS sessions are resumed after the first connection, as in the browser.
  "TLS first" is the full handshake.

### 0c. The title's limits, again

- `port/webkit/test/browser/write-test.sh matrix base chunk` (about 20
  minutes): is the staircase of 2026-11-26 still there on this firmware and
  build?
- Listing and free space from the title: a small probe in the development
  build (not written yet; an hour): `opendir`, `fdopendir(open(O_DIRECTORY))`,
  `getdirentries`, `sceKernelGetdents`, and `statfs`/`statvfs` looked up at
  run time, on `/data/ps5webkit/users/<id>/browser/cache` and
  `/system_tmp/ps5wk`.

### 0d. How much the NetworkProcess writes

Not written yet (about half a day): in development builds, count the
NetworkProcess payload's `write`/`pwrite`/`writev` calls and bytes to
regular files (wrappers in ps5wk-child, `fstat` once per descriptor) and add
them to its `[mem]` line. Then browse normally for an hour, and separately
run a session with a large download and an OPFS page.

**What it decides:** the title's allowance is about 19,000 calls or 1.3 GB
per title process. If an hour's browsing uses a small part of it, the limit
is livable for the cache and cookies (downloads and OPFS would still need a
payload). If it uses most of it, an in-title NetworkProcess needs a payload
to write for it, and question 2's answer is no.

## Gates

**Question 1 (speed). Go on to stage 1 only if all three hold:**

- 0a: the NetworkProcess's main thread is busy for a tenth or more of a
  heavy page's load;
- 0b, idle: the title's main loop does the https bulk and the many test with
  at least **1.15×** less CPU per MB and per request than the payload (the
  gate Spike 14 used);
- 0b, busy: on the main loop the tests lose less to the loading page than
  they gained idle (requests/s and MB/s no worse than the payload's in the
  same busy run, and no read waiting over 250 ms).

If the title's thread passes and the main loop fails the busy run, the
title's CPUs help but its main loop is the wrong place. That would point at
moving libsoup's I/O off the NetworkProcess's main thread, which is an
upstream-sized change and not this spike.

**Question 2 (no elfldr for the core). Yes only if** 0c finds a way to list
folders and read free space from the title, and 0d shows normal browsing
stays far below the write allowance. Otherwise the NetworkProcess in the
title still needs a payload beside it for disk work, and the dependency
stays.

**If neither passes: stop**, and write up 0a's profile as the list of what
would make the network faster where it is.

## Stage 1 (only after the gates): the NetworkProcess in the title (about 2-4 weeks, uncertain)

Behind a switch, `/data/ps5webkit/network-in-browser`, only together with
pages in the browser process.

1. **Launch.** `PS5NetworkProcessInTitle.cpp` modelled on
   `PS5WebProcessInTitle.cpp`: the process manager hands the IPC fd to the
   title for `WPE_PROCESS_TYPE_NETWORK`; `NetworkProcess` gets
   `AuxiliaryProcess::initialize`'s per-process parts only. No
   `RunLoop::run()`.
2. **Process-wide state** (the list above): platform strategies that serve
   both, one memory-pressure handler that calls both, the exits guarded.
3. **Synchronous waits.** Mark the NetworkProcess's connections to the
   in-title WebProcess so their messages are dispatched inside its main
   thread waits (as 0133 does for the UI side). Decide what a main-thread
   synchronous XHR does: fail it, or run a nested loop for libsoup's
   sources (its own risk: 0133 notes a page load cut short by async messages
   dispatched inside a wait).
4. **Files.** Whatever 0c and 0d decided: the writes that must leave the
   title, folder listing, free space.
5. **Memory.** The NetworkProcess's heap in the title's direct memory; the
   96 MB memory cache budget against the title's.
6. **Later WebProcesses** (payloads: more tabs' processes, Safer browsing)
   reach the in-title NetworkProcess over the rendezvous as they reach the
   title now. Safer browsing keeps everything in payloads.

**Pass:** pages, video, downloads, cookies kept across a restart, the cache
warm on a second load, clearing website data, 30 minutes of browsing without
a `[stall]` over 250 ms that the profile puts in network code, and the
switch off gives today's build unchanged.

## Stage 2: the loads (2-3 days)

`test/net/net-ab.sh`-style cold and warm loads of the same pages, payload
NetworkProcess against in-title, same build, at least five runs each; the
stall log beside them. **Pass:** load times clearly better (median at least
1.1× faster on the heavy pages) and no more stalls.

## Risks

- **The shared main loop** can cost more than the CPUs give, and it does so
  exactly when a page is busy, which is when it loads things.
- **A NetworkProcess crash ends the browser.** Today WebKit starts another
  and pages reload.
- **The write limit** turns into browser-wide stalls if the estimate in 0d
  is wrong for some site (a page that fills IndexedDB).
- **Memory** moves from 8 GB of flexible memory nobody else uses into the
  title's direct memory.
- **Upstream drift:** a third PS5-only launch path.

## The fetch test

| file | role |
|---|---|
| `port/webkit/apps/common/nettest.c`, `nettest.h` | the test: one libsoup session used as WebKit's NetworkProcess uses it (async sends and reads on one main context, 8 KB per read, priority 10); modes `bulk`, `many`, `conn`; the keys are listed at its top |
| `port/webkit/apps/title/ps5browser.c` | `POST /debug/net-test` (`proc=title` with `thread=new` or `thread=main`, or `proc=payload`), `GET /debug/net-test` for the lines; development builds only, the PIN as for Settings |
| `port/webkit/apps/child/ps5wk-child.cpp` | the task payload `nettest` |
| `port/webkit/test/net/net-serve.py` | the bodies, from the Mac: `/bulk/<MB>`, `/small/<bytes>`, http or `--tls` |
| `port/webkit/test/net/net-test.sh` | `serve`, `run`, `matrix`, `busy`, `summary`, `selftest` |
| `port/webkit/test/net/nettest/nettest-drive.c` | the test on the Mac, for `selftest` |

Each test's lines go to the title log (`[nettest] <place> <pid>: ...`): per
request for small counts, then MB/s and requests/s, the time per request and
to the first byte, DNS/TCP/TLS of the requests that made a connection, CPU
of the test's thread and of the process, context switches, the longest wait
for a read, and the loop probe (a 10 ms timer at the test's priority and how
late it fired).

Not in it: the disk cache, cookies, IPC to a WebProcess, HTTP/2 against the
Mac. It measures the loop, the sockets and TLS, which is the part a move to
the title could speed up.

## Files

| file | role |
|---|---|
| `README.md` | this plan |
| `stage0.md` | 0a-0d's numbers and the gate decision (0b's first pass so far) |
| `results/` | saved `net-test.sh matrix` and `busy` runs, profiles' summaries |
