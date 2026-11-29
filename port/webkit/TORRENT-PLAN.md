# BitTorrent in the download manager: plan

Status: phases 0 and 1 done (2026-11-29): the daemon is built and tested on
the Mac and the console. Phase 2's first pass works on the console: a
`.torrent` from a page to an installed app, and a magnet link, each going
on with the browser closed (results below). Left in phase 2: the checks
listed under "Not checked on the console yet" (now only the 503), and the
log watch. Phase 3 (the settings, `/dlm`, quit on close) is done and
checked on the console. Phase 5 (the LAN page) was done, then dropped:
torrents from a phone are in Downloads (`/dlm`) and the daemon listens on
loopback only (*Decided* 7). Phase 4 is done but for
exFAT on USB, which needs a drive to measure (2026-11-29, results below).

## Goal

The browser's Downloads take a `.torrent` file or a `magnet:` link like any
other download: the same list, progress, pause, resume and remove, and the
same steps once it is finished (unpack, install an app, make an image, move
to another drive). Torrents keep going when the browser is closed.

## Decisions

- **The engine is libtorrent-rasterbar 2.0.16** (the newest 2.0, 2026-11-23;
  2.1 is a newer series, not needed), with the Boost 1.84 headers (headers only, nothing of Boost
  built). It covers magnet links (DHT, BEP 9/10), PEX, LSD, uTP, encryption,
  UPnP/NAT-PMP, v1/v2/hybrid torrents and fast resume. Writing our own client
  was ruled out: PS5Torrent's hand-written C client is the evidence (one
  16 KiB request in flight per peer, no magnet metadata, no resume, no
  listener; its own audit, `docs/PLANO_COMPATIBILIDADE_E_DESEMPENHO.md`).
- **It runs as a resident payload of its own, `parallax-torrent.elf`,** not in
  the title and not in the download service (`apps/child/dl-job.c` ends with
  the title). Like `tools/launcher` (resident on 9031) and ShadowMountPlus:
  sent to elfldr, it stays until it has nothing left to do or the console
  sleeps or restarts. It only runs while there are torrents (below). It
  doesn't link WebKit, so it stays small and builds without the WebKit tree.
- **The browser talks to it over loopback HTTP + JSON,** like
  `common/ps5launchers.c` talks to ShadowMountPlus and Kraken Mount: easy to
  test with `curl`. Loopback only: a phone or computer goes through the
  browser's `/dlm` (*Decided* 7).
- **Finished torrents go through the jobs we already have:** the browser
  sends the download service a `job` (extract, install, image, move) on the
  finished files, as for an HTTP download. The daemon only downloads and
  seeds.

## What is known from other PS5 projects

PS5 Backup Center (`consolecenterstudio/ps5-backup-center`, GPL-3.0, ships
libtorrent 2.0.11 in its resident engine) and PS5Torrent
(`Phoenixx1202/PS5Torrent`, GPL-3.0, a libtorrent 2.0.12 lab ELF next to its
C client) found the same things independently:

| Problem on the PS5 | Fix |
| --- | --- |
| No `getrandom()` in the payload libc | PS5Torrent: patch `config.hpp`/`random.cpp` to use `arc4random_buf()` under `__PROSPERO__` (`src_libtorrent/patches/0001-ps5-arc4random.patch`). PBC: a `getrandom()` shim over `/dev/urandom` (`engine/lab/bt/ps5_compat.cpp`). **We need neither:** built with OpenSSL, libtorrent takes its random numbers from `RAND_bytes` and never calls `getrandom()` (`port/deps/build.sh libtorrent` checks the archive for it). |
| libtorrent 2's default storage maps files into memory: "Cannot allocate memory" for big files (a 49 GiB image) | `session_params::disk_io_constructor = lt::posix_disk_io_constructor` (both), with `always_pwrite` (PS5Torrent) |
| The first exception crashed: `__cxa_throw` came from `libSceLibcInternal`, which doesn't know the payload's unwind tables | Link our libunwind, libc++abi and libc++ before the system libraries (PBC `build-system/build.py`). Ours (`toolchain/libcxx19`) has exceptions, RTTI and the LLVM unwinder, and `build.sh` links it already; the spike throws one on purpose to check. |
| Build defines | `TORRENT_DISABLE_LOGGING`, `TORRENT_USE_I2P=0`, `TORRENT_NO_DEPRECATE`, `BOOST_ASIO_ENABLE_CANCELIO`, `BOOST_ASIO_NO_DEPRECATED`, `BOOST_EXCEPTION_DISABLE`, `BOOST_ASIO_HAS_STD_CHRONO`; `-femulated-tls` |

PBC builds libtorrent without OpenSSL, so HTTPS trackers don't work there.
We have OpenSSL 3.5.9 in the sysroot and build with it.

Both projects are GPL-3.0, like this one: code can be taken with its origin
in THIRD-PARTY-NOTICES.md. The plan only needs the patch and the settings
above, not their code.

## The daemon

```
ps5browser (title) --HTTP 127.0.0.1:<api>--> parallax-torrent.elf --peers--> internet
       |                                            |
       +-- dl-job (download service) <-- job on finished files
```

- **Where:** `port/webkit/apps/torrent/` (`parallax-torrent.cpp`, the libtorrent
  wrapper, the HTTP server). libtorrent and the Boost headers are steps in
  `port/deps/build.sh` (fetched by version and SHA-256, the patch applied,
  static `libtorrent-rasterbar.a` into the sysroot). The daemon builds with
  the deps toolchain file (`port/deps/ps5-wpe.cmake`), outside the WebKit
  build, as `port/webkit/build.sh torrent`. It also builds on the Mac, for
  the tests.
- **State:** `/data/ps5webkit/torrent/`: `settings.json`, one resume file per
  torrent (written through a temporary file and a rename), `torrent.log`
  (rotated), `torrent.lock`.
- **One copy:** `flock` on `torrent.lock` (the system drops it however the
  process ends), and the API port answering `/api/status`, as PBC does.
- **Output:** stdout/stderr are the elfldr connection, gone once the sender
  disconnects. Everything goes to `torrent.log`; `SIGPIPE` is ignored.
- **Ports:** nothing reserves ports on the PS5, so no number is safe for
  sure. What the code finds out matters more than the number.
  - Taken by others: elfldr 9021, ftpsrv 2121, ShadowMountPlus 10101,
    Kraken Mount 8097. PS5 Backup Center uses 52370-52373 for its API and
    6891-6899 for peers. PS5Torrent uses 12389 for its panel and a random
    peer port. Ours: the launcher 9031, the link server 9040, the Mac's log
    server 9999.
  - **The API:** 9041 first, next to our 9040, then 9042-9049. The daemon
    writes the port it got to `/data/ps5webkit/torrent/port`, and the
    browser reads that file. `/api/status` answers
    `"app": "parallax-torrent"`, and the browser checks that before it sends
    the token, so it never takes another program on that port for the
    daemon. It is on 127.0.0.1 only. UPnP never opens this port on the
    router, only the peer port.
  - **Peers:** not 6881-6889, every client's default, which some ISPs slow
    down. At first start the daemon picks a random port in 20000-60000
    (avoiding 52370-52373) and keeps it in `settings.json`. It must stay
    the same for UPnP and for a port forwarded by hand. If that port is
    busy, the next few are tried and the log says so. The port can be
    changed in Settings.
- **API** (JSON; id = the info hash in hex):

  | Request | Does |
  | --- | --- |
  | `GET /api/status` | version, listen port, DHT nodes, total rates, whether it is the only copy |
  | `GET /api/torrents` | each torrent: name, state, progress, rates, peers/seeds, ETA, size, save path, error |
  | `GET /api/torrent/<id>` | details: files and their progress, trackers, ratio, times |
  | `POST /api/add` | `{magnet}` or `{torrent: base64}` or `{path}`, with `save_path`, `paused` |
  | `POST /api/torrent/<id>/pause`, `/resume`, `/recheck` | |
  | `POST /api/torrent/<id>/remove` | `{delete_files}` |
  | `POST /api/settings` | rate limits, active downloads, seeding limits, DHT, UPnP, encryption |
  | `POST /api/quit` | resume data saved, then exit |

- **No web page can drive it:** a page in the browser can reach
  `127.0.0.1`. Every request needs an `X-PS5WK-Token` header with the token
  from `/data/ps5webkit/torrent/token` (made at first start), and the daemon
  never answers CORS preflights, so a cross-origin `fetch` can't send it.
- **Settings to start from:** `posix_disk_io`, `always_pwrite`, the disk
  cache and the number of connections kept small (memory: each payload also
  costs about 300 of 8192 system page tables, patch 0018's notes), resume
  data saved every minute while it changes and when a torrent pauses or
  finishes (phase 1 made it a minute, not 5), alerts only for errors,
  status and storage.

## The browser

- **Starting it, only when there is work:** the browser never starts the
  daemon just because it opened. Someone who never adds a torrent never
  pays for it: about 300 page tables, memory and an open peer port. The
  title sends `/app0/parallax-torrent.elf` to elfldr and waits for the API
  (about 5 s) in two cases. One is a torrent being added while `/api/status`
  doesn't answer. The other is the browser opening when there are
  unfinished torrents from before (after rest mode or a restart, say). It
  can tell from the resume files in `/data/ps5webkit/torrent/`, without
  the daemon. The daemon must survive the title ending, as `ps5wk-relaunch`
  does; the spike checks this for an ELF the title sent.
- **Ending itself when it's done:** once every torrent has finished and
  none is still seeding, the daemon saves its resume data and exits. A
  torrent stops seeding when seeding is off, when it reaches the ratio or
  time limit, or when it is paused. The daemon waits a minute first, so
  adding the next torrent straight after doesn't start a new copy. A
  torrent paused by hand counts as nothing to do, so the daemon doesn't stay
  up for it. The browser starts it again when that torrent is resumed. It
  also exits with nothing to do when started with no torrents (a failed add,
  say).
- **Adding:** `ps5wk_downloads_response_policy` takes
  `application/x-bittorrent` and `.torrent` responses. The file is fetched
  as now, then given to the daemon. A `magnet:` navigation goes to a "Add
  torrent?" dialog, which picks the folder as for a download (the user's
  downloads folder first) and adds it.
- **The Downloads list** (`downloads.c`): torrent rows next to HTTP
  downloads, from `/api/torrents`, polled once a second while the list is
  shown. X pauses or resumes, Square removes (a second press also deletes
  the files), the details card shows peers, seeds, ratio and files, and the
  dialog of a finished torrent offers what a finished download does (open in
  Files, unpack, install, image).
- **The download manager page** (`dlm.c`, `parallax://downloads` and `/dlm`
  on the link server): the same rows, and "Add a magnet link" (typing a
  magnet link on a phone is easier than with the controller).
- **Settings:** Torrents on or off (on by default; off: a `.torrent` is
  saved like any other file and a `magnet:` link shows a short message
  pointing to the setting); keep downloading and seeding after the
  browser closes (on by default: the daemon stays until it has nothing
  left to do; off: the title sends `/api/quit` as it winds down); speed limits; stop seeding at a ratio or after a time; DHT,
  UPnP, encryption.

## The phases

Each phase ends with a check on the console. Times are rough.

### 0. Spike (1-2 days): go or no-go

- libtorrent, the Boost headers and the patch built into the sysroot.
- A minimal `parallax-torrent.elf`: a magnet link or a `.torrent` from
  `/data/ps5webkit/torrent/job.txt`, download to `/data`, log progress.
- Passes when, on the console: a known public torrent (a Debian ISO)
  finishes from a magnet link through DHT with its hash checked; the same
  from a `.torrent`; an HTTPS tracker answers; a deliberate `throw` is caught;
  pausing and starting again uses its resume data and doesn't download it
  again; the ELF keeps running after the elfldr connection closes and after
  the title that sent it is killed.
- Measured: download speed to the internal drive, peak memory, ELF size.

**Results (2026-11-29, 13.60, internal drive, Debian 13.8.0 netinst,
794.8 MB):** go.

- **Build:** `port/deps/build.sh torrent` (Boost 1.84 headers, then
  libtorrent 2.0.16: static, OpenSSL 3.5.9, 26 s) and
  `port/webkit/build.sh torrent`. No patch was needed. The ELF is 9.6 MB
  stripped (12.9 MB not). It imports no C++ runtime from the system: the
  build fails if it imports `__cxa_throw` and the like.
- **Exceptions:** a `throw` of ours and one from inside libtorrent
  (`parse_magnet_uri`) were both caught, in every run.
- **Magnet through DHT only** (no tracker in the link): metadata in 5.0 s
  (1.2 s once the DHT knew peers). 213 MB in about 45 s, then it stopped
  (`stop_after_mb`) and saved its resume data.
- **Resume:** the next run loaded it ("checked: 26.54% already there") and
  fetched only the rest, 599 MB in 90 s (6.65 MB/s on average, up to
  156 peers). The recheck of every piece took 3 s and matched.
- **elfldr connection closed** (the sender killed at 38%): it went on and
  finished (`torrent.log`). That the title can be killed under a payload
  it sent is already shown by `ps5wk-relaunch`, which does it on every
  restart. The daemon itself is checked from the title in phase 2.
- **.torrent file** (Debian's HTTP tracker and HTTPS web seeds, plus HTTPS
  trackers), into an empty folder: finished in 88 s (9.17 MB/s on average,
  11 MB/s at best). The recheck matched.
- **HTTPS:** the web seed on cdimage.debian.org served data, and its
  archive URL answered 404 (13.8.0 isn't archived yet), so the TLS
  connection and the certificate check work with the CA bundle in
  `/data/ps5webkit/etc/ssl`. An HTTPS tracker answered (8 peers).
- **UPnP** mapped the peer port (TCP and UDP) on the router every time.
- **Peak memory** (`ru_maxrss`): 34-42 MB through peers and trackers. It
  was 163 MB from the first seconds of the `.torrent` run, which had the
  web seeds. Phase 1 found this was the measurement, not the web seeds
  (below).
- **Open for phase 1:** Debian's plain-HTTP tracker
  (`bttracker.debian.org:6969`) timed out from the console in both runs
  that used it, though it answers the Mac in 2 s. The download didn't need
  it, but HTTP trackers must work. Phase 1 found this was the tracker
  (below).
- **For phase 4 (exFAT):** the files grow to their last written piece at
  once (a partial file was 762 of 795 MB). On exFAT that means the system
  writing zeros up to there.

### 1. The daemon (about a week)

- The wrapper, the API, state and resume, one copy, the token, the log.
- Tests on the Mac (`port/webkit/test/torrent/`): a local seeder (libtorrent
  on the Mac, the peer added by hand), add, pause, resume, remove, restart
  in the middle, a broken `.torrent`, a wrong token, a cross-origin request,
  and the daemon exiting by itself a minute after its last torrent is done
  (and not while one is still seeding).
- Leaks: memory, file descriptors and threads stay level under load. This
  is a stress test of the daemon's own code on the Mac, not a 24-hour run
  on the console. libtorrent runs for months in qBittorrent and Deluge, and
  what's new is ours. A day of downloading and seeding Linux ISOs would
  find little more, at the cost of a day of upload. Over time on the
  console, the daemon's 5-minute log lines (memory, heap, threads, fds)
  are watched through phase 2, where the browser starts it in normal use.

**Results (2026-11-29):** done.

- **What there is:** `apps/torrent/parallax-torrent.cpp` (the daemon),
  `http.cpp`/`http.hpp` (an HTTP/1.1 server on `poll()` in the main
  thread: one request per connection, 16 KiB of header, 16 MiB of body,
  32 connections, 15 s each) and `json.hpp`. It builds with
  `port/webkit/build.sh torrent` (9.8 MB stripped).
- **The API** is the table above, plus:
  - `GET /api/settings`.
  - `trackers` and `peers` (`"ip:port"`) on `/api/add`. Adding a torrent
    that's already there returns `"existing": true` and gives it those
    trackers and peers.
  - `/api/status` without the token answers only
    `{"app":"parallax-torrent","version":"1"}`. With the token it adds
    `has_work`, `ends_in` (seconds until it ends itself, or null),
    `memory_mb` (resident), `heap_mb` (allocated and not freed), `threads`
    and `fds`. Every 5 minutes the log has a line with the same figures.
- **Torrent states** in `/api/torrents`: `metadata`, `checking`, `queued`
  (libtorrent's queue holds it), `downloading`, `seeding`, `paused`
  (paused by hand), `finished` (done, not seeding) and `error`.
- **Files:** besides the plan's, the daemon writes `torrents.json` (the
  list as `/api/torrents` gives it) every 15 s while it changes, and at
  exit with `"running": false`, so the browser can show the torrents while
  the daemon isn't running. It also writes `port` once it's ready, and
  removes it at exit.
- **The defaults:**
  - Seeding on, until a ratio of 1.0 or 24 hours, whichever comes first
    (`seed_ratio`, `seed_minutes`; 0 means no limit). A torrent resumed by
    hand after its limit counts again from then.
  - 3 active downloads and 5 active seeds; 200 connections.
  - Speed limits also apply to peers on the LAN. libtorrent leaves LAN
    peers out by default; qBittorrent's default includes them.
  - Web seed requests up to 2 MiB (libtorrent's default is 16 MiB, each
    one buffered).
  - uTP on (`utp`).
- **Resume data:** written when a torrent is added (a magnet link gets
  none from libtorrent until its metadata comes). It's written again on
  metadata, finish, pause and resume, every minute while it changes, and at
  exit. Killed without warning (a crash; rest mode, perhaps), it starts
  from the last save and downloads again what came after. That is at most
  a minute's worth, and nothing breaks. libtorrent trusts its resume data
  and doesn't check the files.
- **Mac tests** (`test/torrent/torrent-test.sh`, 66 checks, about 75 s):
  - `mac-libtorrent.sh` builds the same libtorrent for the Mac.
  - Two copies of the daemon run: a seeder and a leech with the seeder as
    their only peer. DHT, LSD, UPnP and uTP are off, and the seeder is
    held to 1.5 MB/s.
  - API checks:
    - The token: missing, wrong, and the file being 0644.
    - Refused: another site's `Origin`, a rebinding `Host`, and a
      preflight (405, no CORS headers).
    - Bad input: a broken `.torrent`, a broken magnet link, a missing path,
      a bad `save_path`, and an unknown or bad setting (nothing changes).
  - The download:
    - Add a `.torrent` by path; adding it again gives the same one.
    - SIGKILL in the middle, then it carries on.
    - Pause (nothing more comes in, and it counts as nothing to do), then
      resume.
    - SIGTERM in the middle, then it carries on from its resume data.
    - Finished: the files match the seeder's, and the details list each
      file's progress.
  - Ending itself:
    - It doesn't end while seeding.
    - Seeding off: the torrent stops seeding and the daemon ends itself.
      `port` goes, and `torrents.json` says it isn't running.
    - Started again with only a finished torrent, it ends itself again.
      Removing that torrent with its files deletes them.
  - A magnet link, with its metadata from the peer; then a second copy on
    the same folder is refused; `/api/quit`; a recheck; settings changed
    while it runs.
  - The second copy took 9042 because the first had 9041.
  - Also with `SANITIZE=1` (ASan and UBSan): clean.
- **The leak test** (`test/torrent/torrent-test.sh stress`, about 70 s):
  - The load:
    - 100,000 API requests, 4 at a time: good ones; refused ones (no or
      wrong token, another site's `Origin`, a preflight); broken ones (not
      JSON, unknown ids); and 1.4 MB bodies.
    - Settings changes, and 100 rounds of adding 20 torrents and removing
      them with their files.
    - 40 connections that send half a request or nothing. That is more
      than the 32 it takes. They're all dropped after 15 s.
  - Results:
    - The live heap went from 1,953,584 to 1,964,912 bytes (+11 KB, a
      tenth of a byte per request).
    - `leaks` found 0 leaked bytes.
    - fds and threads stayed the same.
    - 6,000 requests/s.
  - The live heap comes from macOS's `heap` tool. The resident size
    (15 MB, 42 MB after the burst, 17 MB later) and malloc's own "in
    use" both count what the allocator keeps and hands back up to a
    minute later, so neither shows a leak.
- **On the console,** with a magnet link that never gets its metadata (so
  nothing downloads): 20,000 requests from the Mac (115 a second over the
  LAN), every answer right. The heap stayed at 2.0-2.1 MB (Sony's
  `malloc_stats_fast`; FreeBSD's `mallctl` isn't exported), resident
  15 MB, 23 fds and 3 threads.
- **Console** (13.60, the internal drive, Debian 13.8.0 netinst, driven
  from the Mac with `curl` through `debug-lan`):
  - **Started with no torrents:** it ended itself after 60 s, as planned.
  - **A magnet link** with an HTTP tracker (opentrackr) and an HTTPS one,
    then the same as a `.torrent` by path (`"existing": true`).
  - **Pause, resume and `/api/quit`** at 15.8%; started again, it carried
    on from 18% with no recheck.
  - **Finished** at up to 11 MB/s, with 185 peers.
  - **Removed with its files,** then added again from the `.torrent` (the
    web seeds): finished in about 70 s.
  - **The elfldr connection closed** while it seeded, and it went on.
  - **Seeding off:** the torrent stopped seeding, and the daemon ended
    itself 60 s later.
- **Memory:** current RSS (`kern.proc.pid`, as `apps/child` reads it):
  - 15 MB idle.
  - 26-39 MB while downloading at 100-185 peers, the web seed run included
    (37 MB at most).
  - 32 MB seeding.
  - The 163 MB of phase 0 was `ru_maxrss`. On the PS5 that starts with
    what elfldr had when it started the payload: this build read 145 MB
    at uptime 0, with no torrents. The daemon no longer reports it.
- **Threads and files:** 3 threads; 40-130 fds, rising and falling with
  the peers.
- **The plain-HTTP tracker:** opentrackr's HTTP tracker answered the
  console (scrape: 40 seeds, 20 leechers). Debian's tracker
  (`bttracker.debian.org:6969`) times out from the Mac too, over IPv4 and
  IPv6: it was down, and the PS5 was fine.
- **For development:** files in the state folder, as elfldr passes no
  arguments.
  - `debug` logs every libtorrent alert, peers and trackers too.
  - `debug-lan` makes the API listen on every address (still with the
    token), for `curl` from a computer.
  - Neither is there normally. Phase 5's LAN page replaces `debug-lan`.
- **Left for phase 2:**
  - The browser may add a torrent just as the daemon begins to end
    itself. From then on (`"ending": true`), `/api/add` answers 503. The
    browser must then start a new copy once the old one is gone (`port`
    removed, the lock free).
  - A paused torrent that is resumed doesn't reconnect to a peer it was
    connected to in the last minute (libtorrent's `min_reconnect_time`).
    That doesn't matter with a real swarm, where trackers and the DHT give
    peers again at once, as on the console.
- **Watched in phase 2:** the 5-minute log lines over long runs, with
  torrents downloading and seeding.

### 2. The browser, first pass (about a week)

- Starting the daemon, adding from `.torrent` and `magnet:`, the rows, the
  details card, X and Square, and finished torrents into the existing jobs.
- Console: a torrent from a web page to an installed app, with the browser
  closed in the middle and opened again.
- Over the phase, in normal use: the daemon's 5-minute log lines (memory,
  heap, threads, fds) in `torrent.log` stay level over long runs with
  torrents downloading and seeding. This takes the place of phase 1's
  24-hour run.

**Results so far (2026-11-29):**

- **What there is:**
  - `apps/common/ps5torrent.c` is the client for the daemon's API: plain C
    and POSIX, tested on the Mac (`test/torrent/client-test.c`, run by
    `torrent-test.sh`). It reads `port` and `token`, and checks that
    `/api/status` is the daemon's before the token goes to that port.
  - `apps/title/torrents.c` is the browser's side. One worker thread does
    all the talking. It asks for the list every second while a torrent
    downloads or its rows are on screen, otherwise every 5 s. While the
    daemon isn't running it reads `torrents.json` when that changes. It
    starts the daemon through wpe-ps5's `run_task_elf` (task `torrent`).
    Five seconds after the browser opens, unfinished torrents in
    `torrents.json` start it too. A copy that answers an add with 503
    (ending) is waited out, then a new one is started.
  - In `downloads.c`:
    - Torrent rows sit in the list with the downloads, newest first. Magnet
      links waiting for an answer come first.
    - X pauses or resumes. Square cancels, and the second press deletes the
      files. R2 opens the details. A complete torrent's dialog offers
      Unpack and install, Unpack, Install (packages; an image leaves the
      list first, as installing moves it), Stop seeding or Seed again, Show
      in Files, Details, Remove from the list (the files stay) and Delete
      the files.
    - A finished `.torrent` download goes to the daemon, its files into the
      download's folder, and its row gives way to the torrent's. A response
      that is `application/x-bittorrent`, or whose path ends in `.torrent`,
      is saved as a download.
    - The torrents' files count as in use for Files.
    - The toolbar ring counts torrents that are downloading.
  - In `browserui.c`'s decide-policy, a `magnet:` navigation never loads:
    "Add this torrent?" opens over Downloads with the folder choices of a
    download. At most 8 links wait at once.
  - `package.sh` puts `parallax-torrent.elf` (stripped) in the title folder,
    building it when its sources changed.
  - Licences: libtorrent and Boost are in THIRD-PARTY-NOTICES.md.
- **Daemon changes:**
  - Each row has `files` and `path` (the one file, or the torrent's
    folder): what the jobs get. They need `query_torrent_file`.
  - Started by the browser, it reads the launch line on stdin. Its echo
    then has no `[torrent]` of its own, as the relay adds one.
  - Started while the last copy is ending (port file gone, lock held), it
    waits up to 30 s for the lock instead of exiting.
- **Mac:** 79 checks, adding the client, the row fields and the lock
  wait. A race in the old magnet test (the leech could end itself first)
  is fixed.
- **Console** (13.60; `test/torrent/serve-e2e.py` serves the page, a
  web-seeded `.torrent` of a spike title, PPSA99009 with 8 MB of padding,
  and a magnet link to a seeder on the Mac):
  - **The `.torrent` link:** the folder dialog, then "Starting the torrent
    service". The daemon answered in 0.5 s and the download's row became
    the torrent's.
  - It finished from the web seed (10.3 MB). The browser was then closed
    and opened again, and it found the daemon running with its torrent.
  - **Unpack and install** from the torrent's dialog: unpacked, moved to
    `/data/homebrew/PPSA99009` and handed to ShadowMountPlus, which
    registered it. The torrent kept seeding `app.zip`. Uninstalled
    afterwards.
  - **The magnet link:** a page's link opened "Add this torrent?". The
    metadata came from the Mac peer in 1 s. The browser was closed at
    about 40% and opened again. The download finished meanwhile (3.1 MB),
    and both files match the seeder's (SHA-256).
  - **Square** on a torrent that was still downloading removed it and its
    files.
- **Found on the console:**
  - `access()` in a PS5 title says no for files that are there
    (`titlesys.c`): the first try said the daemon wasn't in the build. The
    title and the client check with `open()`.
  - libtorrent's SSRF mitigation refuses a web seed on a LAN address with
    a query string. That was the test's URL; `serve.py --real-rate` paces
    without one.
  - The daemon's lines reach the browser's log only while the browser that
    started it runs (its stdout is that elfldr connection). `torrent.log`
    has everything.
- **Not checked on the console yet:**
  - ~~The daemon started at browser open because of unfinished torrents in
    `torrents.json`~~: checked in phase 3 (keep running off, the browser
    closed and opened again: started 5 s after, answered in 0.5 s).
  - The 503 while it ends (the window is a moment: with no torrents
    left, saving takes milliseconds).
  - ~~Stop seeding, Seed again~~ (phase 3, from `/dlm`: the same code as
    the TV dialog's), ~~and Square on a complete torrent~~ (the menu, by
    the browser API's buttons: armed, then its files deleted).
  - ~~The details card~~ (R2: folder, size, files, state, peers, shared,
    added and done, info hash).
  - ~~A `.torrent` with the "ask where" setting off~~ (from `/dlm`'s Add:
    saved at once, handed on, the daemon started again after it had ended
    itself, and the torrent finished from the web seed).
- **Left for phase 3:**
  - The Torrents setting (`ps5wk_torrents_enabled()` is always on for
    now).
  - The `/dlm` page.
  - `/api/quit` when keeping torrents running is off.
- **For phase 5:** ~~the `debug-lan` file works in a release build too~~:
  dropped, the LAN page took its place.

### 3. The download manager page and settings (a few days)

- The page's torrent rows and "Add a magnet link", the settings, and
  `/api/quit` on close when keeping torrents running is off.

**Done (2026-11-29):**

- **The settings** (`torrents.c`; Settings, Downloads, "Torrents", and
  `/dlm`'s Settings tab): Torrents on or off, keep going when the browser
  closes, download and upload speed (all torrents together), seeding (a
  ratio of 0.5, 1 or 2, none, or don't seed) and seeding time (1 hour to a
  week, or none), DHT, UPnP and NAT-PMP, encryption (preferred, required,
  off) and the peer port (one typed, or back to a random one). The panel
  also shows whether the service runs, its peer port and DHT nodes.
  - They are the console's, not a PS5 user's: `/data/ps5webkit/torrents.ini`.
  - "Torrents" and "keep going" are the browser's. The rest are the
    daemon's own (`settings.json`). A change made in the browser is marked pending and sent
    when the daemon next answers (at once if it runs). With nothing
    pending, the browser takes the daemon's values each time it connects,
    and every 5 s while the settings are shown.
  - The peer port refuses ours and the other homebrew's ports (*Ports*).
    `peer_port: 0` makes the daemon pick a new one at random (new in the
    daemon's API).
  - Off: the daemon is asked to end (its torrents wait in `torrents.json`),
    magnet links say torrents are off, a `.torrent` is saved as a file,
    nothing starts the daemon and the page refuses what needs it. On
    again: started if there is work, as when the browser opens.
  - Keep going off: `ps5wk_downloads_wind_down` sends `/api/quit`. The
    torrents carry on at the next browser start (the 5-second look).
- **`/dlm`** (the phone's page, `parallax://downloads` on the TV):
  - "Add a torrent": a magnet link, with the folder (the default, this
    user's Downloads or a favourite), or an `http(s)` address of a
    `.torrent`, which downloads like a link and is handed on. On the TV
    and on a phone or computer alike.
  - Magnet links a page opened ("Add this torrent?") as cards too: add
    into a folder, or not.
  - The torrents, with what the TV offers: pause, resume, check the files,
    remove (files kept) and cancel (files deleted) with a second press;
    when complete, unpack and install, unpack, install (a package or an
    image), stop seeding or seed again, show in Files, remove, delete.
  - `do=torrent|magnet|torrent-ask|torrent-url|torrent-settings` in
    `downloads.c` (`manageTorrent`); `/dlm.json` has `torrents`,
    `torrentAsks`, `torrentService` and `torrentSettings`.
- **The address bar:** a typed `magnet:?` link (or one sent from a phone)
  goes to "Add this torrent?", not to a search.
- **Console** (through the link server with a PIN, and screenshots):
  - The settings change the daemon at once ("settings changed" in its log),
    refusals say why (a taken port, a port below 1025, a bad ratio).
  - Keep going off: closing the browser ended the daemon ("asked to
    (/api/quit)"). Opening it again started it from `torrents.json`.
  - Peer port 41739 → 45678 (typed) → 53663 (back to random); UPnP mapped
    it on the router.
  - Torrents off: the daemon ended, a magnet link was refused, the page
    said so; on again: the daemon started.
  - A magnet link added from the page, then cancelled with its files; one
    typed in the address bar opened "Add this torrent?", and the page
    answered it.
  - The daemon's own settings changed while it was down (`settings.json`
    by FTP): the browser took them when it connected. A change made while
    it was down was sent when it started.
  - Both pages' scripts pass `node --check`; the Mac tests: 82.

### 4. Hardening (a week, depending on what the measurements show)

- **exFAT USB:** pieces arrive in random order, and exFAT has no sparse
  files (`common/ps5fetch.h`): a write far past the end makes the system fill
  the gap with zeros first. Measure on the console. Choices: download to
  `/data` and then move the files (the download service's `move` job), or
  preallocate the whole file (`storage_mode_allocate`), slow once at the
  start. The free-space check comes first either way.
- **Games:** slow down (or pause) while a game is in front, as
  ShadowMountPlus holds its scans. Which app is in front: as the launcher's
  `status` finds it.
- **Rest mode and restart:** the daemon is gone after either. Its resume
  data is enough, and the browser starts it again when it opens and there
  are unfinished torrents.
- Incoming connections: UPnP, and a note for people who forward the port by
  hand.

**So far (2026-11-29):**

- **Free space (done):** the daemon pauses a downloading torrent that the
  drive can't hold the rest of (its free space less 128 MiB kept free),
  with why as its error ("Not enough space: it needs 2.1 GB more, the drive
  has 900 MB free"). The browser shows it as failed with that text, and
  Retry resumes it, which checks again at once. Checked when a torrent is
  added, when its metadata comes, when it's resumed and every 10 s. Mac
  tests: `--free-mb` gives every drive that much.
- **Games (done):** a thread of the daemon's asks every 10 s which big app
  is running (`sceLncUtilGetAppIdOfRunningBigApp`, as the launcher's
  `status`; `libSceSystemService`). Any but the browser: the "games"
  setting (Settings, "While a game is running") slows torrents down
  (1 MiB/s down, 64 KiB/s up, 30 connections at most, or less if the
  user's limits are lower; the default), pauses them all, or lets them
  carry on. `/api/status` has `game`, and the settings say it. On the
  console: the GL probe title (PPSA99016) opened with the browser closed:
  "PPSA99016 is running: torrents slow down", then "has ended: torrents at
  full speed again" when it was closed. Mac tests: the `debug-app` file.
- **Notifications (added after phase 5):** a torrent that finishes
  downloading while the browser isn't in front (closed, or a game in
  front: the same 10 s look) is a PS5 notification, "<name> has finished
  downloading (4.49 GB)" (`sceKernelSendNotificationRequest`). Only after
  real downloading in that run: not a recheck, nor a restart with it done.
  The "notify" setting (Settings, "Tell me when a torrent finishes"; `/dlm`;
  the LAN page), on by default. Mac tests: a `notifications` file. Not yet
  seen on the console.
- **Rest mode and restart:** nothing more was needed. The browser starts
  the daemon when it opens and `torrents.json` has work (checked in phase
  3).
- **Incoming connections:** UPnP mapped the peer port on this router (TCP
  and UDP, in the log). The Peer port setting's help says to forward it by
  hand if UPnP doesn't.
- **Not done: exFAT USB.** It needs a USB drive on the console to measure
  (there was none). Until then a torrent saved to an exFAT drive writes
  pieces where they fall.

### 5. The LAN page (a few days): dropped

**Dropped (2026-11-29), after it was done.** A phone reached it through
the browser anyway (the link server's QR code, `/torrents`, the app bar),
because the daemon ends itself with nothing to do and its port isn't
always there; with the browser closed, nothing led to it but a bookmark.
It did nothing `/dlm` doesn't, but take a `.torrent` file from the phone.
And it was a second door on the LAN with its own PIN check. So the daemon
listens on 127.0.0.1 only, `lanpage.hpp`, the LAN PIN check, `--data`, the
link server's `/torrents` and the torrent QR code in Settings went, and
the app bar's tabs are Send link, Downloads and Settings. `http.cpp`
keeps its limits for other addresses, and the daemon's gate lets no body
in from one. `torrent-test.py`'s `lan` checks became `loopback_only`
(118 checks in all). What follows is the record of what was built.

The daemon serves its own page at `http://<ps5>:<port>/` (9041 unless it had
to fall back), so torrents can be managed from a phone or a computer while
the browser is closed.

- **What it does:** the same as the browser's torrent rows. You can see
  progress, rates, peers and files; pause, resume, recheck and remove
  (with or without the files); add a magnet link, a `.torrent` file or a
  URL; and change the speed and seeding limits. No unpack or install jobs:
  those go through the download service, which needs the browser. The
  page polls `/api/torrents` once a second while it is visible.
- **The link server's rules, the same files:** with
  `/data/ps5webkit/push-off`, the daemon listens on loopback only and
  there's no LAN page. A PIN in `/data/ps5webkit/push-pin.txt` is needed
  on every LAN request (`X-PS5-PIN` or `?pin=`, the page asks for it once
  and keeps it). The token is only for loopback. As with the link server,
  no CORS headers are sent, and a request with an `Origin` must come from
  the address it was sent to, which must be an IP, `localhost`, a name
  without dots or a `.local`/`.lan`/`.home` name, so another web page can't
  drive it, through DNS rebinding either. Both files are read at start, and
  again when the browser sends `/api/settings` after either one changes.
- **Without a PIN, anyone on the LAN can add torrents and delete what they
  downloaded.** That is the same trust the link server and `/dlm` already
  give the LAN, but the page says so at the top, with a pointer to
  Settings.
- **Finding it:** the browser's `/dlm` page and Settings link to the
  daemon's page at the port in `/data/ps5webkit/torrent/port`, and the
  start page's QR card can show it.
- **Only while the daemon runs:** it ends itself when there's nothing left
  to do (*Ending itself when it's done*), and then the page can't be
  reached. To add the first torrent from a phone, use `/dlm` on the link
  server (the browser starts the daemon). The page says so if a request
  fails after it was working.
- **Tests:** on the Mac, the PIN, `push-off`, a cross-origin `fetch`, an
  `Origin` of another site and a rebinding `Host` (refused), and the page
  in Safari and Chrome. On the console, the page from a phone with the
  browser closed.

**Done (2026-11-29):**

- **One change from the above: no PIN, no LAN.** `/dlm` on the link server
  doesn't give the LAN its data or actions without a PIN (it says "needs a
  PIN from another device"), so the premise above was wrong. The daemon
  does the same: without `push-pin.txt` the LAN gets the page and
  `/api/status` only, and the page explains how to set a PIN. Five wrong
  PINs from an address and it waits a minute.
- **The page** (`apps/torrent/lanpage.hpp`, at `GET /`): the torrents with
  progress, rates, peers and their files (and trackers); pause, resume,
  check the files, stop seeding or seed again, remove (files kept) and
  delete, each removal with a second press; add a magnet link or a
  `.torrent` file (sent as base64); speeds, seeding and the games setting.
  It polls once a second while visible; when the daemon stops answering it
  says why it may have ended and links `/dlm` (which starts it). No URL
  adding: the daemon has no HTTP client of its own (the browser's `/dlm`
  takes `.torrent` addresses).
- **What the LAN may do:** no `/api/quit`, no adding by a path on the
  console, save paths only in the download folder and folders in it (the
  review below; first the drives, `/data`, `/mnt/usbN` and `/mnt/extN`),
  and only the speed, seeding, games and notify settings. The token
  still works from loopback; the PIN alone doesn't (a page in the browser).
- **Files:** `push-off` at start: loopback only; made later: the LAN is
  refused. `push-pin.txt` is read again when it changes (looked at every
  2 s at most). They're in the folder above the state folder (`--data` on
  the Mac).
- **Where torrents go:** the browser keeps the daemon's `save_path` at its
  default download folder (this user's, or the one chosen), so torrents
  added from the page land with the rest.
- **Finding it:** Settings, Downloads, "From a phone or computer" gives
  `http://<PS5>:9041/` while the daemon runs (or says a PIN is needed), and
  `/dlm`'s Settings tab links it when opened from another device. The
  start page's QR card doesn't show it (yet).
- **Mac:** 20 checks in `torrent-test.py` (`lan`), from the Mac's own LAN
  address: the page, no PIN, the PIN in the header and in `?pin=`,
  loopback with a PIN but no token refused, another site's `Origin` and a
  rebinding `Host` refused, no preflight, the LAN limits, the wrong-PIN
  wait, `push-off` made later. 113 checks in all.
- **Console:** from the Mac with curl (PIN needed, then the list, the
  settings, deleting a torrent with its files), and the page in Chrome
  (headless, 375 px in a frame and 500 px) against the console: the list,
  the settings, the PIN from the address. The PS5's own browser can't
  open it by the console's LAN address: the network process refuses web
  content that tries (*Connections to the console itself* in the README),
  which is as it should be. Safari not tried.

**The review (2026-11-29),** of all the torrent work, fixed:

- **The LAN can't crowd out the browser** (`http.cpp`): a LAN request's
  body is only read once its header has the PIN (a 16 MiB one without was
  buffered before); loopback has its 32 connections, the LAN 16 of its
  own and 4 from one address, with 5 s for a header and 120 s for an
  admitted body, 32 MiB of LAN bodies at once; an exception (out of
  memory) drops the connection, not the daemon. A request sent with its
  FIN is answered; every reply says `X-Frame-Options: DENY`.
- **Wrong PINs:** ten in a minute from the whole LAN and every PIN is
  refused for five minutes (a device with many addresses got 5 a minute
  from each); the link server has the same limit (10 an address, 20 in
  all). The page stops polling with a PIN that was wrong (it locked itself
  out in 5 s). `push-pin.txt` is read each time (every 2 s at most): its
  mtime + size stamp could miss a shorter PIN. Settings sets the PIN
  ("PIN for other devices", Phone and computer), and the link server
  takes it at once.
- **The LAN saves only into the download folder** (option a): the drives
  let a PIN holder write or delete files anywhere on them.
- **An alert for a torrent removed meanwhile** threw `invalid torrent
  handle` out of the main loop and the daemon ended without saving: each
  alert is caught, the removed are skipped, and anything else thrown in
  the loop ends it properly. 50 rounds of 30 removes during metadata
  passed (it ended in about 20).
- **A v2 magnet link whose torrent is hybrid** went at the next start
  (its resume file checked against the v1 hash only): either hash now,
  and adding its `.torrent` again finds the same torrent.
- **Check the files on a paused torrent** runs it for the check and pauses
  it again (libtorrent left it at 0%, unchecked). A recheck doesn't send
  the "finished" notification again.
- **settings.json** with a key this version doesn't know loses only that
  key (all of them before); the daemon's JSON is always valid UTF-8
  (U+FFFD for a byte that isn't); the free space is shared by the torrents
  on a drive.
- **The browser:** a `.torrent` from a page asks first, like a magnet
  link, with its files; a folder that already has its name asks for a
  second press. Magnet links are checked as the daemon checks them, and a
  page can't open the dialog without a press while another waits. A
  settings push the daemon refuses goes again one at a time (one bad
  value lost them all), a 5xx is sent again in 30 s, and a peer port set
  here wins over the daemon's. A remove or add sent again after no answer
  is taken as done. Torrent ids and numbers from the daemon are checked;
  torrents.ini is written by one thread at a time. Settings, Downloads
  shows the LAN page's address as a QR code on the PS5.
- **Mac:** 143 checks (the LAN limits, the PIN change, the save folder,
  the hybrid magnet link, recheck while paused, UTF-8, settings.json).
  Not on the console yet.

### 6. Later, if wanted

- A system notification when a torrent finishes while the browser is closed.
- A watch folder; making a torrent from a file to share.

## Risks

- **libtorrent may not build or run as is:** the spike is there for this.
  Two other projects got it to build, one ships it, and the fixes they needed
  are known.
- **Memory with big torrents and many peers:** limits in the settings. In
  phase 1, 26-39 MB at up to 185 peers; the leak test found nothing. The
  5-minute log lines are watched over long runs in phase 2.
- **Slow writes on exFAT:** phase 4; the internal drive works anyway.
- **How it looks:** a torrent client in a PS5 homebrew browser will be read
  as a piracy feature. Torrents are on by default (decided), so the rest
  matters more: no search or index of torrents in the browser, and
  documentation and examples with legal content only (Linux images).

## Decided (2026-11-29)

1. The name is `parallax-torrent.elf`. The API is on 9041, then
   9042-9049, with the port written to `torrent/port`. Peers use a random
   port, kept once chosen.
2. Torrents are on by default.
3. Downloading and seeding go on after the browser closes, by default. The
   daemon ends itself once nothing is left to do.
4. ~~The LAN page is wanted: phase 5.~~ Dropped: 7.
5. A PIN by default, so the phone pages work at once: with no
   `push-pin.txt` the browser makes up a random 4-digit one at start
   (not one fixed PIN, which every console would share). Settings shows
   it and the QR code carries it (`?pin=`); "No PIN" leaves an empty file.
6. ~~The phone's way in is `http://<PS5>:9040/torrents` on the link server,
   which is up whenever the browser is: it starts the service if needed
   and sends the phone on to 9041. Settings' QR code and the Torrents tab
   of the phone pages' app bar point there. An open LAN page keeps the service from ending.~~
   Dropped with the LAN page: 7.
7. No LAN page (phase 5 dropped): torrents from a phone or computer are in
   Downloads on the link server (`/dlm`, with the PIN), with "Add a
   torrent" there as on the TV. The daemon listens on 127.0.0.1 only.
