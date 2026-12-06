# WPE WebKit dependencies for PS5 payloads

Static libraries for WPE WebKit, cross-built with ps5-payload-sdk into
**`toolchain/wpe-sysroot`**: Milestone 1 (browsing, no media) and
Milestone 2 (GStreamer, [below](#milestone-2-gstreamer)). Package list, versions
and state: [STATUS.md](STATUS.md).

```sh
port/deps/build.sh               # every step, in order (4.5 min from scratch on the M4 Max)
port/deps/build.sh --list        # step names
port/deps/build.sh glib libsoup  # single steps
port/deps/build.sh m2            # Milestone 2: dav1d, FFmpeg, GStreamer (~4 min)
port/deps/build.sh all           # both
KEEP=1 port/deps/build.sh glib   # keep toolchain/wpe-deps/{src,build}/glib for debugging
port/deps/smoke/build.sh         # console smoke test payload
port/deps/smoke/upload-runtime.sh && port/deps/smoke/run.sh
port/deps/smoke/build.sh gst && port/deps/smoke/run.sh toolchain/wpe-deps/build/smoke/gstsmoke.elf
```

Each step downloads a pinned tarball into `toolchain/wpe-deps/dl` (sha256
checked), extracts it into a new empty `toolchain/wpe-deps/src/<pkg>`,
applies `patches/<pkg>/*.patch`, builds with `-O2 -g0 -fPIC
-ffunction-sections -fdata-sections`, installs into the sysroot and deletes
the source and build trees. Host tools: Homebrew `ninja nasm bison glib`
(for `glib-mkenums` etc.), `gperf`, Python 3; meson 1.7.2 is installed into
`toolchain/wpe-deps/venv` by the `tools` step. `tools/mkpatch.sh` turns edits
in a kept source tree into a patch.

## Layout

```
toolchain/wpe-sysroot/
  include/  lib/*.a  lib/pkgconfig/*.pc  lib/cmake/  lib/gio/modules/*.a
  share/pkgconfig/  share/fontconfig/conf.avail/ (upstream snippets, reference)
  share/ps5webkit-runtime/   console runtime tree, mirrors /data/ps5webkit
```

The `.pc` files use `prefix=${pcfiledir}/../..`, so the sysroot is
relocatable and **`PKG_CONFIG_SYSROOT_DIR` must be empty**. CMake config
files in `lib/cmake` contain absolute paths.

## Using the sysroot

### CMake (WebKit)

```sh
cmake -G Ninja -S WebKit -B build \
  -DCMAKE_TOOLCHAIN_FILE=$REPO/port/deps/ps5-wpe.cmake \
  -DPORT=WPE ...
```

`ps5-wpe.cmake` includes the SDK's `prospero.cmake` (FreeBSD/x86_64,
`CMAKE_SYSROOT` = SDK target, find mode ONLY) and adds:

- `CMAKE_FIND_ROOT_PATH += toolchain/wpe-sysroot`, so `find_library`,
  `find_path` and `find_package` see `lib/`, `include/`, `lib/cmake/`;
- `PKG_CONFIG_EXECUTABLE = port/deps/pkg-config-ps5`, which sets
  `PKG_CONFIG_LIBDIR=<sysroot>/lib/pkgconfig:<sysroot>/share/pkgconfig`,
  `PKG_CONFIG_PATH=` and `PKG_CONFIG_SYSROOT_DIR=` and always passes
  `--static` (every library is an archive, so `Libs.private` is needed);
- `PS5_WPE_SYSROOT`, `PS5_LIBCXX19_DIR` variables.

Without the toolchain file, the equivalent environment is:

```sh
export PKG_CONFIG=$REPO/port/deps/pkg-config-ps5   # or:
export PKG_CONFIG_LIBDIR=$REPO/toolchain/wpe-sysroot/lib/pkgconfig:$REPO/toolchain/wpe-sysroot/share/pkgconfig
export PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR=
cmake ... -DCMAKE_FIND_ROOT_PATH=$REPO/toolchain/wpe-sysroot
```

The toolchain file does not change compile flags. C++ that must use libc++ 19
(WebKit) adds `-nostdinc++ -isystem $PS5_LIBCXX19_DIR/include/c++/v1` and links
`-nostdlib++ libc++.a libc++abi.a libunwind.a` from `$PS5_LIBCXX19_DIR/lib`,
as `spikes/04-jsc/build.sh` does. C++ deps here (harfbuzz) were compiled
against libc++ 19 headers. WebKit also needs `-DLD_PACK_RELATIVE_RELOCS=OFF`
(the SDK loader ignores DT_RELR).

### Meson

```sh
meson setup build --cross-file $REPO/port/deps/ps5-cross.ini
```

Paths in it are relative to the file (`@DIRNAME@`); it sets the SDK
compilers, `-O2 -g0 -fPIC`, libc++ 19 for C++, `pkg-config-ps5`, and
`pkg_config_libdir`.

## What OptionsWPE (WebKit 15486a0178) needs, and what is here

Unconditional `find_package(... REQUIRED)`: GLib 2.70 (GioUnix, Thread,
Module), HarfBuzz 2.7.4 with ICU, ICU 70.1, JPEG, **Epoxy 1.5.4**, Soup3,
**XkbCommon 0.4.0**, LibXml2 2.9.13, PNG, SQLite3, Threads, WebP (demux),
ZLIB, Freetype 2.9. All are in the sysroot.

Option-dependent, with the settings we suggest for Milestone 1:

| WebKit option | default | needs | here |
| --- | --- | --- | --- |
| `USE_OPENSSL` (private) | OFF | OFF: libgcrypt 1.7 + libtasn1; ON: OpenSSL 3 | **use `-DUSE_OPENSSL=ON`**: OpenSSL 3.5.9 is here (glib-networking needs it anyway); libgcrypt/libtasn1 not built |
| `USE_WOFF2` | ON | libwoff2dec, unless FreeType has brotli | FreeType is built with brotli, so `WOFF2Checks` turns `USE_WOFF2` off and FreeType decodes WOFF2 |
| `ENABLE_XSLT` | ON | libxslt 1.1.13 | built |
| `USE_LCMS` | ON | lcms2 | built |
| `USE_AVIF` | ON | libavif 0.9 | **not built**: `-DUSE_AVIF=OFF` |
| `USE_JPEGXL` | ON | libjxl 0.7 | **not built**: `-DUSE_JPEGXL=OFF` |
| `ENABLE_WPE_LEGACY_API` | ON | libwpe | not built: `-DENABLE_WPE_LEGACY_API=OFF` (WPEPlatform only) |
| `ENABLE_WPE_PLATFORM_DRM` / `_WAYLAND` | ON | libinput, udev / wayland | `OFF` |
| `USE_GBM`, `USE_LIBDRM` | ON | gbm, libdrm | `OFF` (also forces `ENABLE_GPU_PROCESS` off) |
| `USE_LIBHYPHEN` | ON | libhyphen + dictionaries | `OFF` |
| `USE_LIBBACKTRACE` | ON | libbacktrace | `OFF` |
| `USE_ATK` | ON | atk, atk-bridge | `OFF` |
| `ENABLE_SPEECH_SYNTHESIS` | ON | flite or spiel | `OFF` |
| `ENABLE_SPELLCHECK` | ON | enchant | `OFF` |
| `ENABLE_JOURNALD_LOG` | ON | libsystemd | `OFF` |
| `USE_SYSPROF_CAPTURE` | ON | libsysprof-capture | `OFF` |
| `ENABLE_INTROSPECTION`, `ENABLE_DOCUMENTATION` | ON | gobject-introspection, gi-docgen | `OFF` |
| `ENABLE_VIDEO`, `ENABLE_WEB_AUDIO`, `ENABLE_MEDIA_STREAM`, `ENABLE_WEB_CODECS` | ON | GStreamer | `OFF` for Milestone 1 |
| `ENABLE_WEBDRIVER`, `ENABLE_BUBBLEWRAP_SANDBOX` | ON | – | `OFF` (no use on the console) |

## Linking a payload

`pkg-config-ps5 --libs <modules>` gives a complete static link line. Then
add libc++ 19 (harfbuzz, ICU and WebKit are C++). The smoke test links like
this (`smoke/build.sh`):

```sh
prospero-clang -o smoke smoke.o -Wl,--gc-sections \
  $(port/deps/pkg-config-ps5 --libs libsoup-3.0 gioopenssl gio-unix-2.0 fontconfig freetype2 harfbuzz openssl xkbcommon) \
  -nostdlib++ $LIBCXX/lib/libc++.a $LIBCXX/lib/libc++abi.a $LIBCXX/lib/libunwind.a
```

Things a consumer must know:

- **TLS is a static GIO module.** Link `gioopenssl` (pkg-config module,
  `lib/gio/modules/libgioopenssl.a`) and call, once, before any TLS use:
  ```c
  extern void g_io_openssl_load(GIOModule *module);
  g_io_openssl_load(NULL);   /* registers GTlsBackendOpenssl */
  ```
  Nothing is loaded from `GIO_MODULE_DIR` (payloads have no dlopen for our
  code). `gioenvironmentproxy` (proxy from `http_proxy`/`https_proxy`) is
  also built: `g_io_environmentproxy_load(NULL)` if wanted. GLib's own
  modules (local file monitor, etc.) are built into libgio already.
- **CA bundle**: OpenSSL is configured with
  `OPENSSLDIR=/data/ps5webkit/etc/ssl`, so glib-networking's default
  database (`X509_STORE_set_default_paths`) reads
  **`/data/ps5webkit/etc/ssl/cert.pem`** (Mozilla bundle from curl.se,
  2026-10-20). `SSL_CERT_FILE` overrides the path.
- **Fonts**: libfontconfig's compiled-in default config is
  **`/data/ps5webkit/etc/fonts/fonts.conf`** (`FONTCONFIG_FILE` overrides).
  It lists `<dir prefix="relative">../../fonts</dir>` (=
  `/data/ps5webkit/fonts`) and the cache `/data/ps5webkit/cache/fontconfig`.
- **XKB data**: libxkbcommon's default include path is
  **`/data/ps5webkit/share/xkb`** (xkeyboard-config 2.43; `XKB_CONFIG_ROOT`
  overrides). WPEPlatform's `wpe_keymap_xkb_new()` compiles evdev/pc105/us
  from it.
- **libps5compat** (our shim, `compat/`): memmem, getline/getdelim, resolver
  stubs (`res_query` etc. fail with HOST_NOT_FOUND; only GResolver SRV/MX
  lookups use them), empty fstab, and fixes for libkernel calls that return
  errno values (below), linked with
  `-Wl,--wrap=readlink,--wrap=eaccess,--wrap=faccessat,--wrap=link,--wrap=symlink,--wrap=ppoll`.
  `ps5compat.pc`, and `Libs.private` of `glib-2.0.pc`, `gio-2.0.pc`,
  `fontconfig.pc` and `xkbcommon.pc`, carry `-lps5compat` plus those flags.
  **WebKit should link with them too** (`pkg-config-ps5 --libs ps5compat`):
  WTF/libc++ `std::filesystem` call readlink, and the wrap only fixes
  objects linked with the flag. Each function is
  its own object, so a second memmem (WebKit's shim) does not clash.
  Empty `libm.a`/`librt.a` exist so `-lm`/`-lrt` resolve (libm lives in
  libSceLibcInternal).
- **ICU**: `libicudata.a` (full, 31.9 MB) is what `icu-uc.pc` links;
  `libicudata-slim.a` (18 MB) is a drop-in alternative.
- **libepoxy** dlopens `libEGL.so.1`/`libGL` on first GL call; a
  CPU-painted WebProcess never makes one. In the title, this epoxy's
  dlopen/dlsym are answered by `apps/title/dlshim.c`: GL comes from
  WebKit's ANGLE.
- **No translations**: gettext is proxy-libintl (stubs).

## PS5 libc findings (13.60, from the smoke test)

- **Some libkernel calls return the errno value as a positive result**
  instead of -1 with errno set (`smoke/libcprobe.c` checks 28 calls):
  `readlink` (regular file → 22, missing → 2), `eaccess` and `faccessat`
  (→ 78 ENOSYS, even for existing paths), `link` and `symlink` (→ 45
  EOPNOTSUPP), `ppoll` (→ 3, no revents). `access`, `stat`, `lstat`, `open`,
  `mkdir`, `rmdir`, `unlink`, `rename`, `chmod`, `utimes`, `truncate`,
  `chdir`, `close`, `dup2`, `fcntl`, `fsync`, `statfs` and `poll` behave
  normally. The pattern looks like syscalls the payload sandbox doesn't
  allow; expect more of them and check return values when something odd
  happens.
  - glib: `ppoll` is disabled at configure time on PS5 (patch). With it,
    GMainContext sources on sockets never fired in worker threads, so every
    glib-networking TLS handshake timed out.
  - readlink: wrapped in libps5compat (lstat first). fontconfig failed to
    load its config without it.
  - eaccess/faccessat: wrapped, falling back to `access()`. libxkbcommon
    rejected its XKB directory without it.
  - link/symlink: wrapped to return -1/errno. Hard and symbolic links fail
    on /data (EOPNOTSUPP).
- `<malloc.h>` is a hard `#error` in the SDK headers (as on FreeBSD).
- No `F_KINFO`, no procfs: `g_unix_fd_query_path()` returns
  `G_FILE_ERROR_NOSYS`.
- Missing from every SDK library: iconv, memmem, getline, BIND resolver
  (`res_*`, `dn_*`), fstab functions, `getauxval`, `eventfd`.
- `getaddrinfo`, TCP sockets, `poll`, pthreads, `realpath` and OpenSSL's
  default entropy source (`RAND_bytes`) work in payloads.

## Milestone 2: GStreamer

`build.sh m2` adds dav1d 1.5.1, FFmpeg 7.1.1 (decoders only) and GStreamer
1.28.8 (core, -base, -good, -bad, gst-libav), all static.

**Use it from WebKit with `-DUSE_GSTREAMER_FULL=ON -DUSE_GSTREAMER_GL=OFF`.**

- `lib/libgstreamer-full-1.0.a` is one archive with every GStreamer library,
  the plugins below, FFmpeg + dav1d, and `gst_init_static_plugins()`
  ([gst/gststaticplugins.c](gst/gststaticplugins.c)). It is what upstream's
  gstreamer-full produces, and what `USE_GSTREAMER_FULL` links
  (`GSTREAMER_FULL_LIBRARIES`) without needing any WebKit change.
- libgstreamer is built with `gstreamer-static-full`, so **`gst_init()`
  itself calls `gst_init_static_plugins()`**: no registration code in WebKit,
  no plugin directories, no registry file (`registry=false`). A consequence:
  `libgstreamer-1.0.a` alone does not link without the full archive (the
  symbol lives there).
- **After rebuilding a GStreamer package** (a patch to gst-plugins-good, say),
  run `port/deps/build.sh gst-full` too: the browser links the full archive,
  not the package's own. Then relink by hand: the WebKit build doesn't list
  the archive as an input, so ninja keeps the old binaries (`rm
  toolchain/wpe-webkit/build-radv/bin/ps5wk-child
  toolchain/wpe-webkit/build-radv/bin/ps5browser`, then `build.sh build`;
  `package.sh` links the title's own copy each time). Check with `strings`
  for a message the change added.
- Remaining link dependencies (`pkg-config-ps5 --libs gstreamer-full-1.0`):
  glib/gio/gobject/gmodule, libsoup-3.0, libxml2, OpenSSL, zlib, which WebKit
  links anyway.
- `USE_GSTREAMER_GL` must be OFF: gst-plugins-base is built without GL (no
  `gstreamer-gl-1.0`; payloads have no GL). Without `USE_GSTREAMER_FULL`,
  `GStreamerChecks.cmake` would also demand `gstreamer-gl-1.0` and
  `gstreamer-mpegts-1.0` as find_package components.
- `ENABLE_MEDIA_RECORDER`, `ENABLE_MEDIA_STREAM`, `ENABLE_WEB_RTC`: OFF (no
  encoders are built).

Plugins registered (`gst-inspect` names in brackets):

| module | plugins |
| --- | --- |
| core | coreelements [queue, queue2, multiqueue, typefind, tee, identity, fakesink, capsfilter, ...] |
| -base | app [appsrc, appsink], playback [playbin3, decodebin3, parsebin, uridecodebin3, urisourcebin], typefindfunctions, audioconvert, audioresample, videoconvertscale, volume, pbtypes, rawparse, subparse, gio |
| -good | isomp4 [qtdemux], matroska [matroskademux], audioparsers [aacparse, mpegaudioparse, ...], adaptivedemux2 [hlsdemux2, dashdemux2, mssdemux2], id3demux, apetag, icydemux, wavparse |
| -bad | videoparsersbad [h264parse, h265parse, vp9parse, av1parse, ...], mpegtsdemux [tsdemux], mpegpsdemux, id3tag |
| gst-libav | avdec_h264, avdec_h265, avdec_vp8, avdec_vp9, avdec_libdav1d (AV1), avdec_aac, avdec_opus, avdec_mp3, avdec_flac, ... |

Not registered: `soup` (souphttpsrc; it is built because adaptivedemux2
needs it, but WebKit fetches media through its own webkitwebsrc). Not built:
GL, mse (WebKit has its own MSE), encoders, ALSA/pulse sinks (audio output is
the PS5 backend's job), orc. adaptivedemux2 links libsoup and uses OpenSSL
for HLS AES-128.

HLS goes through adaptivedemux2's `hlsdemux2` (WebKit patch 0033 keeps its
rank; port/webkit/README.md, *HLS streams*). -bad's legacy `hls` plugin is
not built: playbin3's urisourcebin refuses it (not streams-aware).

FFmpeg configuration: `--disable-everything` plus decoders aac, aac_fixed,
aac_latm, mp3, mp3float, opus, vorbis, flac, pcm_s16le/f32le, h264, hevc,
vp8, vp9, libdav1d; matching parsers; avfilter (buffer/format/yadif/scale)
and swresample. No demuxers, protocols, encoders or network.

Notes for the WebKit side:

- Frame-threaded decoding works when each stream has its own streaming
  thread (a queue/multiqueue after the demuxer, as WebKit's pipelines have).
  Spike 9 found throughput collapses above 8 decoder threads on the PS5; set
  `max-threads=8` on avdec_* (auto picks 16 there).
- The hardware decoder element (libSceVideodec2) and the hole-punch sink
  are not here; they are port work.
- gst-libav normally refuses `lib*` decoders. Our patch keeps
  `avdec_libdav1d` (FFmpeg's native AV1 decoder needs a hwaccel, and
  GStreamer's dav1ddec is in gst-plugins-rs) and fixes non-direct-rendering
  output so its frames are not dropped.

Smoke test (`smoke/gstsmoke.c`, `smoke/results/*-gst-all-pass.log`):
`gst_init`, 40 element factories, MP4 (H.264 + AAC) and WebM (VP9 + Opus)
demuxed from memory through appsrc, then each stream decoded (H.264, AAC,
VP9, Opus, AV1). 9/9 PASS on the console.

## Console runtime tree

`share/ps5webkit-runtime` is copied to **`/data/ps5webkit/`** by
`smoke/upload-runtime.sh` (FTP, port 2121):

```
/data/ps5webkit/etc/ssl/cert.pem            Mozilla CA bundle
/data/ps5webkit/etc/fonts/fonts.conf        from runtime/etc/fonts/fonts.conf
/data/ps5webkit/fonts/                      Noto Sans/Serif (4 styles), Sans Mono (2), Sans CJK (Regular, Bold TTC),
                                            Arabic/Hebrew/Devanagari/Thai (2), Bengali, Tamil, Armenian, Georgian,
                                            Ethiopic, Symbols, Symbols 2, Math, Color Emoji; OFL-*.txt
/data/ps5webkit/share/mime/globs2           file extension -> MIME type (runtime/share/mime/globs2)
/data/ps5webkit/cache/fontconfig/           fontconfig cache (written on first FcInit)
/data/ps5webkit/share/xkb/                  xkeyboard-config data
```

About 63 MB. Fonts are fetched by the `fonts` step (not committed).

## Patches

| patch | why |
| --- | --- |
| `libffi/0001-ps5-no-ms_abi.patch` | clang rejects `__attribute__((ms_abi))` for x86_64-sie-ps5; the Win64 ABIs are rejected at `ffi_prep_cif` instead |
| `glib/0001-ps5-configure-memalign-ppoll.patch` | don't use `memalign` (needs the `#error` `<malloc.h>`); don't use `ppoll` on PS5 (broken in libkernel, see above) |
| `glib/0002-unix-fd-query-path-no-F_KINFO.patch` | SDK headers lack `F_KINFO`; fall back to "not supported" |
| `glib/0003-gsocket-ps5-tcp-receive-buffer.patch` | The console's TCP receive buffer starts at 64 KiB and auto-grows to 128 KiB at most, so a connection had at most 128 KiB in flight per round trip: 0.43-0.69 MB/s from a CDN 188 ms away (strmfree.pk's segments on TikTok's Singapore CDN; the Mac 2.2 MB/s), and 2.2-2.4 MB/s from Cloudflare's speed test (the Mac 28 MB/s). A socket may ask for up to 512 KiB (4 MiB is granted 512 KiB; measured with a test payload, plain HTTP: 1.15 MB/s on the 188 ms path). GIO now asks for 512 KiB on the IPv4/IPv6 stream sockets it creates itself (`g_socket_constructed`, before connect, since the window scale is fixed in the SYN; adopted fds are left alone): libsoup in the NetworkProcess, hlsdemux2's own downloads, the download manager. In the browser: `fetch()` of the 4.3 MB segment 0.60-0.69 -> 2.40-2.45 MB/s, Cloudflare's 25 MB 2.20-2.40 -> 5.17-9.26 MB/s. `PS5WK_TCP_RCVBUF=<bytes>` (child.env) changes the size, `0` keeps the system default |
| `gst-libav/0001-keep-avdec_libdav1d.patch` | register avdec_libdav1d (only AV1 decoder here), and don't drop frames from decoders without direct rendering (they stayed DECODE_ONLY) |
| `gst-plugins-base/0002-decodebin3-stop-slot-tasks-before-reset-lock.patch` | decodebin3's PAUSED->READY reset freed its multiqueue slots with the SELECTION_LOCK held; releasing a slot's multiqueue pads joins the pad's streaming task, and that task can be waiting for the same lock in `multiqueue_src_probe` (stream-start, caps, EOS): the thread that set the state (WebKit's main thread, suspending an off-screen muted video from a style recalc) waited forever. The multiqueue stops its tasks in its own PAUSED->READY, but activates pads made in READY, so a slot made during the state change (a pad an upstream streaming thread added) still has a running task. The reset now deactivates every slot's active source pad (stopping its task) without the lock first, and frees the slots once no slot has an active pad with the lock held (slots are only made with it held). Not fixed upstream (main as of 2026-11-02 still frees the slots under the lock) |
| `gst-plugins-good/0001-adaptivedemux2-downloadhelper-stop-quit-not-lost.patch` | adaptivedemux2 (hlsdemux2) starts its download thread at READY->PAUSED and stops it at PAUSED->READY with `g_main_loop_quit` and a join. `g_main_loop_run` marks the loop running when it starts, so a quit made before the thread got there (a pipeline sent back to READY right after it started: WebKit suspending an off-screen muted HLS video) was lost and the join waited forever, on WebKit's main thread. The stop now also quits from a high-priority idle source on the download thread's context, which runs once the loop runs (or is drained by the stop if the loop already ended). Not fixed upstream (main as of 2026-11-02) |
| `gst-plugins-good/0002-hlsdemux2-skip-bytes-before-mpegts.patch` | Some live sites keep their HLS MPEG-TS segments on image CDNs behind an image header (strmfree.pk: a 42-byte WebP RIFF header, `image/webp`, TS from byte 42). hlsdemux2 typefinds the first segment, gets `image/webp`, which maps to no parser, and fails the stream ("Unsupported stream type", `GST_FLOW_ERROR`): the player showed an error a few seconds after play. hls.js and Safari look for the TS sync bytes and play them. hlsdemux2 now does the same: when a segment (not a header or index) doesn't start with 0x47, the stream is MPEG-TS or not typefound yet, and the data doesn't typefind as a type hlsdemux2 takes as it is, it looks in the segment's first 1024 bytes for 5 sync bytes 188 bytes apart (2 for a segment shorter than that) and drops the bytes before them, at the start of every segment. It collects 1964 bytes for the check (less at the end of a segment). Plain TS, fMP4 and packed audio are untouched. Not upstream |
| `gst-plugins-good/0003-hlsdemux2-go-on-when-the-live-window-passes-the-segment.patch` | A live playlist's window can move past the segment being downloaded. strmfree.pk lists 4 segments (about 16 s), less than the 3 target durations hlsdemux2 starts behind the live edge, so it started at the oldest segment; that 1080p segment (about 6 MB) took a couple of seconds, the next playlist update had dropped it ("Could not find a matching segment"), the stream lost sync and sought back to the live head, which again picked the oldest segment: the player stayed in buffering for good. hls.js and Safari go on by media sequence number. Now, when the current segment isn't in the new playlist and the new playlist starts with the next one (sequence + 1, same discontinuity sequence), the playlist update keeps the current segment, and `has_next_fragment`/`advance_fragment` go on with the playlist's first segment. A window that moved further still loses sync as before. Forward playback, whole segments only (not LL-HLS partial ones). `m3u8.c`: re-aligning the stream times from the kept segment (its first PTS off from the playlist's times by over 100 ms, `gsthlsdemux-stream.c` and the WebVTT path in `gsthlsdemux-util.c`) asserted that the segment is in the playlist, an abort (asserts are on); it now goes on from the playlist's first segment, and any other anchor outside the playlist leaves the times as they are (release review, 2026-12-06). Not upstream |
| `gst-plugins-good/0004-adaptivedemux2-flush-on-lost-sync.patch` | adaptivedemux2's lost-sync resync (a seek to the live head from the scheduler thread) sent no flush downstream, then joined the output task in `gst_adaptive_demux_stop_tasks`. With the pipeline paused for buffering (WebKit keeps it paused after play() until buffering reaches 100%), the output task was blocked pushing into decodebin3's full multiqueue, so the join waited for good: no more downloads, the player stuck in buffering (strmfree.pk; a `PS5WK_PROFILE=threads` profile showed the scheduler in `gst_task_join` from `gst_adaptive_demux_handle_lost_sync`). A lost-sync seek while the element isn't PLAYING (or is changing state) now sends flush-start before stopping the tasks and a flush-stop that keeps the running time (`reset_time` FALSE), which the lost-sync path carries on; what was queued downstream is dropped. While playing the queues drain and the output task ends by itself, so there is no flush and what was queued still plays (the first version flushed there too, freezing the picture for as long as the queues held; release review, 2026-12-06). Not upstream |
| `gst-plugins-good/0005-adaptivedemux2-duration-when-a-live-manifest-ends.patch` | adaptivedemux2 takes the duration once, when the first manifest is processed, and a live manifest has none. A live HLS playlist that ends (`EXT-X-ENDLIST`) stopped being live, but the duration query then had no answer (not live, no duration), so the stream stayed without a duration: WebKit kept it live, unseekable (patch 0169 takes liveness from that answer). The query now asks the subclass for the duration when it has none (under the manifest lock it already holds). Checked on the console with a test playlist that grows like a live one and gets its `EXT-X-ENDLIST` after 15 s: duration Infinity, then 40 s and seekable, a seek to 10 s played. Not upstream |
| `libsoup/0001-hsts-db-write-only-real-policy-changes.patch` | the HSTS database is written only for real policy changes (a new host, a removal, includeSubDomains changed, the expiry moved by more than a day or half the max-age), not for every response's expiry refresh: each was an SQLite transaction on the NetworkProcess main thread (journal created, written, deleted). The in-memory policy stays current; stored rows are also no longer rewritten at startup |
| `libsoup/0002-cookie-jar-db-batch-writes.patch` | the cookie database's writes are queued and written in one transaction (1 s after the first, at 512 waiting, at finalize, and from `soup_cookie_jar_db_ps5_flush_all()` before a payload exits) instead of two transactions per changed cookie on the network thread: 4.7 s of a 7.6 s load of The Verge (`spikes/16-network-in-title/stage0.md`; `port/webkit/test/net/cookie-db-test.sh`) |

## Licenses

| package | license |
| --- | --- |
| ps5compat (ours, `compat/`) | same as this repo |
| zlib | Zlib |
| brotli | MIT |
| libpng | libpng-2.0 (PNG Reference Library License v2) |
| libjpeg-turbo | IJG + BSD-3-Clause (+ Zlib for SIMD) |
| libwebp | BSD-3-Clause |
| expat | MIT |
| libiconv | LGPL-2.1-or-later |
| proxy-libintl | LGPL-2.1-or-later |
| libxml2 | MIT |
| libxslt | MIT |
| SQLite | Public domain |
| libpsl | MIT (built-in list: MPL-2.0 data) |
| FreeType | FTL or GPL-2.0-or-later (we use FTL) |
| HarfBuzz | MIT ("Old MIT") |
| fontconfig | HPND-style (MIT-like) |
| ICU | Unicode-3.0 |
| pcre2 | BSD-3-Clause |
| libffi | MIT |
| GLib | LGPL-2.1-or-later |
| OpenSSL | Apache-2.0 |
| nghttp2 | MIT |
| libsoup | LGPL-2.0-or-later |
| glib-networking | LGPL-2.1-or-later |
| libepoxy | MIT |
| libxkbcommon | MIT |
| xkeyboard-config (data) | MIT/X11-style |
| lcms2 | MIT (the GPL-3 fastfloat/threaded plugins are not built) |
| Mozilla CA bundle | MPL-2.0 |
| Noto fonts | OFL-1.1 |
| dav1d | BSD-2-Clause |
| FFmpeg (as configured: no GPL/nonfree parts) | LGPL-2.1-or-later |
| GStreamer core, -base, -good, -bad, gst-libav | LGPL-2.1-or-later (-bad built with `gpl=disabled`) |

The LGPL libraries are linked statically into GPL-3 payloads (the SDK is
GPL-3), which LGPL allows; publishing the full source, as FEASIBILITY.md §6
plans, covers the relinking requirement.

## Skipped (and why)

- **libgcrypt, libgpg-error, libtasn1**: not needed with `-DUSE_OPENSSL=ON`
  (WebCrypto and PAL crypto then use OpenSSL 3).
- **woff2**: FreeType with brotli decodes WOFF2; WebKit then disables `USE_WOFF2`.
- **libavif + dav1d, libjxl**: optional (`USE_AVIF`, `USE_JPEGXL`); dav1d is
  in `toolchain/ffmpeg-sw` if AVIF is wanted later.
- **libwpe / wpebackend-***: only for `ENABLE_WPE_LEGACY_API`.
- **Noto Color Emoji**: the file's path in googlefonts/noto-emoji moved;
  add it to `FONTS` in build.sh when needed (~10 MB, CBDT).
- zstd for libsoup (optional content coding), gssapi/NTLM, libproxy.
- GStreamer: GL, encoders, audio sinks, the mse plugin, gst-plugins-rs.
