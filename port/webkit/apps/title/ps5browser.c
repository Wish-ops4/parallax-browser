/*
 * ps5browser: the WebKit UIProcess as PS5 title PPSA99207 (Milestone 1).
 *
 * WPE WebKit with the PS5 WPE Platform backend (wpe-ps5): the page is shown
 * on the TV through WebKit's ANGLE on Vulkan (RADV), the DualSense drives it, and the WebProcess
 * and NetworkProcess run as elfldr payloads (/app0/ps5wk-child.elf, launched
 * by WPEProcessManagerPS5). Pages are painted on the CPU (hardware
 * acceleration off) and arrive as shared-memory buffers.
 *
 * Pad (see WPEDisplayPS5.cpp for the full map):
 *   left stick: pointer, X: click (or Enter when the pointer is hidden;
 *   over a link the click goes when X comes up, and X held 0.6 s there
 *   opens the link in a new tab, browserui.c openHoveredLink),
 *   right stick: scroll, D-pad: move between links (spatial navigation),
 *   O: back (when O comes up; held: closes the browser, browserui.c
 *   closeHeld), Options: the browser menu (address bar, tabs, bookmarks,
 *   history: browserui.c), Square: reload,
 *   L2/R2: zoom out/in, L1/R1: previous/next field, Triangle: keyboard
 *   (also opens by itself when X on a field, the D-pad or L1/R1 focus one),
 *   R3 (press the right stick): View in VR (the playing video in the PS VR2
 *   headset; its own controls while there, see viewinvr.c),
 *   L3 (press the left stick): home page,
 *   touchpad: a laptop's touchpad (one finger: the pointer, two: scroll,
 *   press: click).
 * (every button is taken: Settings, and the ad blocker's and the pop-ups'
 * per-site switches on it, are in the browser menu, Options: adblock.c,
 * popups.c)
 *
 * Logs go to the Mac's tools/logserver.sh (LOG_HOST:LOG_PORT) and to
 * /data/ps5webkit/ps5browser.log.
 */
#define SPIKE_NAME "ps5browser"
#include "../common/ps5audioserver.h"
#include "../common/webmem.h"
#include "common/title.h"
#include "adblock.h"
#include "browser.h"
#include "runtime.h"
#include "downloads.h"
#include "files.h"
#include "dlm.h"
#include "popups.h"
#include "qrcode.h"
#include "torrents.h"
#include "../common/webui.h"
#include "settings.h"
#include "profile.h"
#include "viewinvr.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <pthread.h>
#include <sys/filio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <wpe/ps5/wpe-ps5.h>
#include "../common/crashguard.h"
#include "../common/writetest.h" /* development builds: POST /debug/write-test */
#include "../common/nettest.h" /* development builds: POST /debug/net-test */
#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>

/* The Mac running tools/logserver.sh (the build sets it from
 * PS5WK_LOG_HOST; empty: no TCP log, /data/ps5webkit/log-sink can name one). */
#ifndef LOG_HOST
#define LOG_HOST ""
#define LOG_PORT 9999
#endif

#ifndef PS5WK_HOME_URL
#define PS5WK_HOME_URL PS5WK_START_URL
#endif

void g_io_openssl_load(void*);

/* titlemem.c, linked into the title only (the payload-style build of this
 * file has no direct-memory heap): weak, NULL there. */
void ps5wk_title_mem_log(const char* milestone) __attribute__((weak));
size_t ps5wk_title_flexible_free(void) __attribute__((weak));
/* heapprof.c: which code holds the title's malloc memory (on while
 * /data/ps5webkit/heap-profile exists). */
void ps5wk_heapprof_start(void) __attribute__((weak));
void ps5wk_heapprof_snapshot(const char* why) __attribute__((weak));
unsigned ps5wk_title_check_imports(char* out, size_t size, unsigned* total) __attribute__((weak));
const char* ps5wk_title_build_id(void) __attribute__((weak));
/* WebKit's DrawingAreaProxyWCPS5.cpp (WC builds): 1 = GPU compositing on
 * whatever /data/ps5webkit/no-compositing says, 0 = off, -1 = the file. */
void ps5wk_compositing_set_override(int mode) __attribute__((weak));
#ifdef PS5WK_DEBUG_BUILD
static double flexibleMB(void) /* the test URL list's lines */
{
    return ps5wk_title_flexible_free ? ps5wk_title_flexible_free() / 1048576.0 : -1.0;
}
#endif
static void memLog(const char* milestone)
{
    if (ps5wk_title_mem_log)
        ps5wk_title_mem_log(milestone);
}

static WebKitWebView* webView;
static GMainLoop* mainLoop;
static WebKitNetworkSession* networkSession;
static gint64 startedAt; /* Unix seconds: the settings page sees a restart */

/* ---- Clean wind-down (asked by the launcher before it SIGKILLs us) ----
 * tools/launcher "stop" connects to PS5WK_CONTROL_SOCKET and sends "quit".
 * The title then: loads about:blank (the WebProcess stops playback and its
 * GStreamer pipeline, so its audio stream closes), waits for the audio
 * streams to end (2 s at most), ends the WebProcess, stops the audio server
 * (wakes and waits for its threads, closes every sceAudioOut port), and
 * leaves the main loop; main returns and title_exit.c asks the launcher for
 * the SIGKILL, now with nothing playing. The launcher kills it anyway if it
 * is still there after a timeout. (2026-10-28: a SIGKILL request during a
 * media test run left the console wedged.) */
#define PS5WK_CONTROL_SOCKET "/system_tmp/ps5wk/ps5browser-control.sock"
static gint64 windDownStart;

gboolean ps5wk_browser_winding_down(void)
{
    return windDownStart != 0;
}
/* Pages in the browser process (main, setUpInTitleWeb): the first WebProcess
 * runs in the title. */
static int inTitleWeb;

static gboolean windDownStep(gpointer data)
{
    (void)data;
    double ms = (g_get_monotonic_time() - windDownStart) / 1000.0;
    int streams = ps5wk_audio_server_active_streams();
    if (streams && ms < 2000)
        return G_SOURCE_CONTINUE;
    spike_log("wind-down: %d audio stream(s) left after %.0f ms; ending the WebProcess and the audio server", streams, ms);
    if (ps5wk_heapprof_snapshot)
        ps5wk_heapprof_snapshot("wind-down"); /* before the WebProcess's pages go */
    if (webView)
        webkit_web_view_terminate_web_process(webView);
    ps5wk_audio_server_stop();
    spike_log("wind-down: done after %.0f ms; leaving the main loop", (g_get_monotonic_time() - windDownStart) / 1000.0);
    if (mainLoop)
        g_main_loop_quit(mainLoop);
    return G_SOURCE_REMOVE;
}

static gboolean beginWindDown(gpointer data)
{
    (void)data;
    if (windDownStart)
        return G_SOURCE_REMOVE;
    windDownStart = g_get_monotonic_time();
    /* The headset first: Hmd2/VrTracker2 left open could need a reboot. */
    ps5wk_vr_stop(TRUE, "wind-down");
    /* The open tabs, before about:blank replaces the page. */
    ps5wk_browser_close_menu();
    ps5wk_browser_save();
    /* Downloads still running are saved as paused (Resume continues them
     * from their .part files at the next start). */
    ps5wk_downloads_wind_down();
    spike_log("wind-down: quit requested; %d audio stream(s) open; loading about:blank", ps5wk_audio_server_active_streams());
    if (webView)
        webkit_web_view_load_uri(webView, "about:blank");
    g_timeout_add(50, windDownStep, NULL);
    return G_SOURCE_REMOVE;
}

static const char* pushRequest(const char* text, const char* from, char** uriOut);
static void setShownURI(const char* uri);
static void toggleSettings(void);
static char* homeURL(void);
static char* pushNormalize(const char* text, const char** error);

static void* controlThread(void* unused)
{
    (void)unused;
    int fd = -1;
    /* PS5WK_LAUNCH_DIR exists once the first payload made it; a title can
     * only bind in a directory a payload created. */
    while (fd < 0) {
        struct sockaddr_un address;
        memset(&address, 0, sizeof address);
        address.sun_family = AF_UNIX;
        strncpy(address.sun_path, PS5WK_CONTROL_SOCKET, sizeof address.sun_path - 1);
        unlink(address.sun_path);
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd >= 0 && !bind(fd, (struct sockaddr*)&address, sizeof address) && !listen(fd, 4))
            break;
        if (fd >= 0)
            close(fd);
        fd = -1;
        usleep(500 * 1000);
    }
    chmod(PS5WK_CONTROL_SOCKET, 0777);
    spike_log("control: listening on %s", PS5WK_CONTROL_SOCKET);
    for (;;) {
        int client = accept(fd, NULL, NULL);
        if (client < 0) {
            usleep(100 * 1000);
            continue;
        }
        char line[4096] = "";
        ssize_t n = recv(client, line, sizeof line - 1, 0);
        line[n > 0 ? n : 0] = 0;
        if (!strncmp(line, "open ", 5)) {
            /* "open <url>": load it, as tools/ps5open's HTTP request does. */
            line[strcspn(line, "\r\n")] = 0;
            char* uri = NULL;
            const char* error = pushRequest(line + 5, "control socket", &uri);
            char* reply = g_strdup_printf("%s %s\n", uri ? "OK loading" : "ERR", uri ? uri : error);
            send(client, reply, strlen(reply), 0);
            g_free(reply);
            g_free(uri);
        } else if (!strncmp(line, "quit", 4)) {
            static const char reply[] = "OK winding down\n";
            send(client, reply, sizeof reply - 1, 0);
            g_main_context_invoke(NULL, beginWindDown, NULL);
        } else {
            static const char reply[] = "ERR unknown command (quit, open <url>)\n";
            send(client, reply, sizeof reply - 1, 0);
        }
        close(client);
    }
    return NULL;
}
static WPEDisplay* display;
static double zoom = 1.0;

static void logHandler(const gchar* domain, GLogLevelFlags level, const gchar* message, gpointer data)
{
    (void)data;
    const char* kind = (level & G_LOG_LEVEL_ERROR) ? "ERROR" : (level & G_LOG_LEVEL_CRITICAL) ? "CRITICAL"
        : (level & G_LOG_LEVEL_WARNING) ? "WARNING" : (level & G_LOG_LEVEL_MESSAGE) ? "msg" : "info";
    spike_log("[%s %s] %s", domain ? domain : "app", kind, message);
}

static char* uriFromInput(const char* text);
char* ps5wk_uri_from_input(const char* text)
{
    return uriFromInput(text);
}

static char* uriFromInput(const char* text)
{
    while (*text == ' ')
        text++;
    if (!*text)
        return NULL;
    if (strstr(text, "://") || !strncmp(text, "about:", 6) || !strncmp(text, "data:", 5))
        return g_strdup(text);
    /* a magnet link (typed, or sent from a phone): the navigation goes to
     * "Add this torrent?" (browserui.c onDecidePolicy), not to a search */
    if (!g_ascii_strncasecmp(text, "magnet:?", 8) && !strchr(text, ' '))
        return g_strdup(text);
    if (!strchr(text, ' ') && strchr(text, '.'))
        return g_strdup_printf("https://%s", text);
    char* query = g_uri_escape_string(text, NULL, FALSE);
    char* uri = g_strdup_printf("%s%s", ps5wk_settings_search_url(), query); /* Settings: Search engine */
    g_free(query);
    return uri;
}

static gboolean onViewEvent(WPEView* view, WPEEvent* event, gpointer data)
{
    (void)view;
    (void)data;
    if (wpe_event_get_event_type(event) != WPE_EVENT_KEYBOARD_KEY_DOWN)
        return FALSE;
    switch (wpe_event_keyboard_get_keyval(event)) {
    case WPE_KEY_Back:
        /* not into the empty first entry of a new tab */
        ps5wk_browser_go_back();
        return TRUE;
    case WPE_KEY_Reload:
        webkit_web_view_reload(webView);
        return TRUE;
    case WPE_KEY_Tools: /* R3, at its release (not after L3 + R3) */
        spike_log("vr: R3: View in VR");
        ps5wk_vr_toggle();
        return TRUE;
    case WPE_KEY_HomePage: { /* L3 */
        char* home = homeURL();
        spike_log("home: L3, opening %s", home);
        webkit_web_view_load_uri(webView, home);
        g_free(home);
        return TRUE;
    }
    case WPE_KEY_ZoomIn:
    case WPE_KEY_ZoomOut:
        zoom *= wpe_event_keyboard_get_keyval(event) == WPE_KEY_ZoomIn ? 1.15 : 1 / 1.15;
        zoom = zoom < 0.3 ? 0.3 : zoom > 4.0 ? 4.0 : zoom;
        webkit_web_view_set_zoom_level(webView, zoom);
        spike_log("zoom %.2f", zoom);
        return TRUE;
    case WPE_KEY_Menu:
        /* Options is the browser's button (browserui.c takes it first). */
        ps5wk_browser_toggle_menu();
        return TRUE;
    default:
        return FALSE;
    }
}

/* Performance overlay (port/webkit/OVERLAY.md): Settings' "Performance
 * overlay" is the flag file, which the renderer reads at start; a change in
 * Settings applies at once, and the pad's L3 + R3 updates the file. */
#define PERF_OVERLAY_FLAG "/data/ps5webkit/perf-overlay"

static gboolean perfOverlayFlag(void)
{
    int fd = open(PERF_OVERLAY_FLAG, O_RDONLY); /* not access(): see settings.c */
    if (fd < 0)
        return FALSE;
    close(fd);
    return TRUE;
}

static void applyPerfOverlaySetting(void)
{
    gboolean on = perfOverlayFlag();
    if (on != wpe_display_ps5_get_perf_overlay(WPE_DISPLAY_PS5(display))) {
        spike_log("settings: performance overlay %s", on ? "on" : "off");
        wpe_display_ps5_set_perf_overlay(WPE_DISPLAY_PS5(display), on);
    }
}

static void onPerfOverlayToggled(WPEDisplayPS5* d, gboolean enabled, gpointer data)
{
    (void)d;
    (void)data;
    if (enabled && !perfOverlayFlag()) { /* an existing file keeps its options */
        int fd = open(PERF_OVERLAY_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            (void)!write(fd, "1\n", 2);
            close(fd);
        }
    } else if (!enabled)
        unlink(PERF_OVERLAY_FLAG);
}

/* When the page shown started loading: the load times in the log. */
static gint64 loadStart;

/* The test URL list and the debug screenshots, down to testOnload, and
 * testURLFinished and readTestURLs below: development builds only
 * (PS5WK_DEBUG_BUILD, apps/CMakeLists.txt). A release reads neither
 * test-urls.txt, test-onload.js nor debug-screenshot, and starts as when
 * there is no list. */
#ifdef PS5WK_DEBUG_BUILD
/* Debug screen readback: /data/ps5webkit/debug-screenshot (a file, any
 * content) or PS5WK_SCREENSHOT=1. Frames go to /data/ps5webkit/shots as PPM
 * (port/webkit/test/fetch-shots.sh fetches and converts them). */
#define SHOT_DIR "/data/ps5webkit/shots"
static gboolean screenshots;
static unsigned shotCount;

static void captureScreen(const char* name)
{
    if (!screenshots || ps5wk_browser_private()) /* debug-screenshot: not of private pages */
        return;
    char path[256];
    snprintf(path, sizeof path, SHOT_DIR "/%02u-%s.ppm", ++shotCount, name);
    wpe_display_ps5_capture_screen(WPE_DISPLAY_PS5(display), path);
}

/* Test URL list: /data/ps5webkit/test-urls.txt, one URL per line (# comments),
 * optionally followed by how long to stay on it ("<url> 40"; default 12 s).
 * Each is loaded in turn; after it finishes: a screenshot at +2 s and +10 s,
 * load time and memory in the log, then the next one after the dwell. */
static char** testURLs;
static unsigned testDwell[256];
static unsigned testURLCount, testURLIndex, testURLsLoaded;
static guint testTimer;
static gboolean testWaitingForLoad;

static void loadNextTestURL(void);

/* Screenshot series: debug-screenshot containing "series=<ms>x<count>"
 * captures every <ms> ms from each test URL's load start, <count> times
 * (NN-u<url>-s<shot>-<ms after load start>ms.ppm), e.g. to time images appearing. */
static unsigned seriesInterval, seriesCount, seriesTaken;
static guint seriesTimer;

static gboolean seriesShot(gpointer data)
{
    (void)data;
    char name[64];
    unsigned ms = (unsigned)((g_get_monotonic_time() - loadStart) / 1000);
    snprintf(name, sizeof name, "u%u-s%03u-%05ums", testURLIndex, seriesTaken + 1, ms);
    captureScreen(name);
    if (++seriesTaken >= seriesCount) {
        seriesTimer = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static gboolean testTimeout(gpointer data)
{
    (void)data;
    testTimer = 0;
    if (testWaitingForLoad) {
        SPIKE_FAIL("url", "%u/%u %s: not finished after 60 s", testURLIndex, testURLCount, testURLs[testURLIndex - 1]);
        captureScreen("timeout");
        memLog("url timeout");
        testWaitingForLoad = FALSE;
    }
    loadNextTestURL();
    return G_SOURCE_REMOVE;
}

static void loadNextTestURL(void)
{
    if (testURLIndex >= testURLCount) {
        SPIKE_RESULT("urls", testURLsLoaded == testURLCount ? "PASS" : "FAIL", "%u of %u test URLs loaded", testURLsLoaded, testURLCount);
        memLog("test URLs done");
        return;
    }
    const char* uri = testURLs[testURLIndex++];
    spike_log("test URL %u/%u: %s", testURLIndex, testURLCount, uri);
    testWaitingForLoad = TRUE;
    loadStart = g_get_monotonic_time();
    webkit_web_view_load_uri(webView, uri);
    if (seriesTimer)
        g_source_remove(seriesTimer);
    seriesTimer = 0;
    seriesTaken = 0;
    if (screenshots && seriesInterval && seriesCount)
        seriesTimer = g_timeout_add(seriesInterval, seriesShot, NULL);
    testTimer = g_timeout_add_seconds(60, testTimeout, NULL);
}

static gboolean shotAfterLoad(gpointer data)
{
    captureScreen((const char*)data);
    return G_SOURCE_REMOVE;
}

/* /data/ps5webkit/test-onload.js: evaluated in each test URL's page 2 s
 * after it loaded (log-only runs: e.g. port/webkit/test/media/yt-consent.js
 * answers YouTube's cookie dialog, which pauses the video). */
static gboolean testOnload(gpointer data)
{
    (void)data;
    gchar* script = NULL;
    gsize length = 0;
    if (g_file_get_contents("/data/ps5webkit/test-onload.js", &script, &length, NULL)) {
        webkit_web_view_evaluate_javascript(webView, script, (gssize)length, NULL, "test-onload.js", NULL, NULL, NULL);
        spike_log("test-onload.js evaluated (%zu bytes)", (size_t)length);
        g_free(script);
    }
    return G_SOURCE_REMOVE;
}

/* Debug aids: only in development builds (PS5WK_DEBUG_BUILD, those with a
 * log host: apps/CMakeLists.txt). A release has neither the code nor the
 * names of their files, so nothing put in /data/ps5webkit turns them on. */
/* /data/ps5webkit/debug-dialogs (a file, any contents; read at startup): log
 * every alert()/confirm()/prompt() call in every frame, with its message and
 * the JS stack, as a console warning "[ps5wk-dialog] ...". It catches calls
 * to a page's own replacement too: window.alert becomes an accessor that
 * wraps whatever function the page assigns, then calls it as before. A page
 * that swaps alert() for its own "the game crashed" handler never reaches
 * the browser's dialog, so only this shows what the call was. */
static const char debugDialogsSource[] =
    "(function(){try{['alert','confirm','prompt'].forEach(function(name){"
    "function wrap(f){if(typeof f!=='function')return f;return function(){"
    "try{var m=arguments.length?String(arguments[0]):'';var s=(new Error()).stack||'';"
    "console.warn('[ps5wk-dialog] '+name+' in '+location.host+(window===top?'':' (frame)')+': '+m.slice(0,400)+'\\n'+s.split('\\n').slice(1,16).join('\\n'));}catch(e){}"
    "return f.apply(this,arguments);};}"
    "var current=wrap(window[name]);"
    "Object.defineProperty(window,name,{configurable:true,enumerable:true,"
    "get:function(){return current;},set:function(v){current=wrap(v);}});"
    "});}catch(e){}})();";

static void debugDialogsInit(WebKitWebView* view)
{
    int flag = open("/data/ps5webkit/debug-dialogs", O_RDONLY);
    if (flag < 0)
        return;
    close(flag);
    static const char* const allow[] = { "http://*/*", "https://*/*", "file://*/*", NULL };
    WebKitUserScript* script = webkit_user_script_new(debugDialogsSource, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, allow, NULL);
    webkit_user_content_manager_add_script(webkit_web_view_get_user_content_manager(view), script);
    webkit_user_script_unref(script);
    spike_log("debug dialogs: alert/confirm/prompt calls are logged with their stack (/data/ps5webkit/debug-dialogs)");
}

/* /data/ps5webkit/debug-userscript.js (read at startup): a script that runs
 * in every frame of every page at document start, in the page's own world,
 * before any of the page's scripts. For trying a change to what a page sees
 * (e.g. another navigator.vendor for one host, to learn which of a site's
 * builds this engine can run) before it becomes a quirk in the engine. The
 * script should check location.host itself. */
static void debugUserScriptInit(WebKitWebView* view)
{
    gchar* source = NULL;
    gsize length = 0;
    if (!g_file_get_contents("/data/ps5webkit/debug-userscript.js", &source, &length, NULL))
        return;
    static const char* const allow[] = { "http://*/*", "https://*/*", "file://*/*", NULL };
    WebKitUserScript* script = webkit_user_script_new(source, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, allow, NULL);
    webkit_user_content_manager_add_script(webkit_web_view_get_user_content_manager(view), script);
    webkit_user_script_unref(script);
    spike_log("debug user script: %zu bytes run at document start in every frame (/data/ps5webkit/debug-userscript.js)", (size_t)length);
    g_free(source);
}
#endif

/* Site quirks: what one site has to be told for it to serve this browser the
 * page it can run best. A script per quirk, run at document start in every
 * frame of the sites listed with it and nowhere else.
 *
 * navigator.vendor "Google Inc." on ssx3.gamingretro.online (2026-11-25): the
 * site's PS2 engine comes in three builds, and anything whose vendor starts
 * with "Apple" gets the legacy one (no WebAssembly tail calls, no JSPI),
 * because of a crash in Apple's iOS WebKit. That build only advances its
 * renderer in requestAnimationFrame, and a race ran at 4 to 8 frames a second
 * here where the other build runs at 16 to 50. This JSC has both features and
 * runs the modern build (a whole race, no crash). Only this game was tried;
 * the site's other games are not listed.
 * /data/ps5webkit/no-site-quirks (a file, any contents; read at startup)
 * turns the quirks off. */
static const char vendorQuirkSource[] =
    "(function(){try{Object.defineProperty(Navigator.prototype,'vendor',{configurable:true,enumerable:true,"
    "get:function(){return 'Google Inc.';}});}catch(e){}})();";

static void siteQuirksInit(WebKitWebView* view)
{
    int flag = open("/data/ps5webkit/no-site-quirks", O_RDONLY);
    if (flag >= 0) {
        close(flag);
        spike_log("site quirks: off (/data/ps5webkit/no-site-quirks)");
        return;
    }
    static const char* const vendorSites[] = { "https://ssx3.gamingretro.online/*", NULL };
    WebKitUserScript* script = webkit_user_script_new(vendorQuirkSource, WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, vendorSites, NULL);
    webkit_user_content_manager_add_script(webkit_web_view_get_user_content_manager(view), script);
    webkit_user_script_unref(script);
}

#ifdef PS5WK_DEBUG_BUILD /* the test URL list (above) */
static void testURLFinished(gboolean ok, const char* uri, const char* detail)
{
    if (!testWaitingForLoad)
        return;
    testWaitingForLoad = FALSE;
    if (testTimer)
        g_source_remove(testTimer);
    double seconds = (g_get_monotonic_time() - loadStart) / 1e6;
    if (ok)
        testURLsLoaded++;
    SPIKE_RESULT("url", ok ? "PASS" : "FAIL", "%u/%u %s %s in %.1f s: %s; flexible %.1f MB", testURLIndex, testURLCount,
        uri, ok ? "loaded" : "failed", seconds, detail, flexibleMB());
    char milestone[64];
    snprintf(milestone, sizeof milestone, "after test URL %u", testURLIndex);
    memLog(milestone);
    /* Screenshot names: the page's host, e.g. "03-en.wikipedia.org-2s". */
    static char names[16][3][96];
    const char* host = strstr(uri, "://") ? strstr(uri, "://") + 3 : uri;
    size_t hostLength = strcspn(host, "/?#:");
    unsigned slot = testURLIndex % 16;
    snprintf(names[slot][0], sizeof names[slot][0], "%.*s-2s", (int)(hostLength < 80 ? hostLength : 80), host);
    snprintf(names[slot][1], sizeof names[slot][1], "%.*s-10s", (int)(hostLength < 80 ? hostLength : 80), host);
    g_timeout_add(2000, shotAfterLoad, names[slot][0]);
    g_timeout_add(2000, testOnload, NULL);
    g_timeout_add(10000, shotAfterLoad, names[slot][1]);
    ps5wk_vr_selftest_schedule(8);
    unsigned dwell = testURLIndex - 1 < 256 && testDwell[testURLIndex - 1] ? testDwell[testURLIndex - 1] : 12;
    if (dwell >= 34) { /* long stays (video): one more at +30 s, in steady playback */
        snprintf(names[slot][2], sizeof names[slot][2], "%.*s-30s", (int)(hostLength < 80 ? hostLength : 80), host);
        g_timeout_add(30000, shotAfterLoad, names[slot][2]);
    }
    testTimer = g_timeout_add_seconds(dwell, testTimeout, NULL);
}

static gboolean readTestURLs(void)
{
    gchar* contents = NULL;
    if (!g_file_get_contents("/data/ps5webkit/test-urls.txt", &contents, NULL, NULL))
        return FALSE;
    GPtrArray* list = g_ptr_array_new();
    char** lines = g_strsplit(contents, "\n", -1);
    for (char** line = lines; *line; line++) {
        g_strstrip(*line);
        if (**line && **line != '#') {
            char* space = strpbrk(*line, " \t");
            if (space) {
                *space = 0;
                if (list->len < 256)
                    testDwell[list->len] = (unsigned)atoi(space + 1);
            }
            g_ptr_array_add(list, g_strdup(*line));
        }
    }
    g_strfreev(lines);
    g_free(contents);
    testURLCount = list->len;
    g_ptr_array_add(list, NULL);
    testURLs = (char**)g_ptr_array_free(list, FALSE);
    spike_log("test URL list: %u URLs", testURLCount);
    return testURLCount > 0;
}
#endif

/* The WebProcess memory limit (apps/common/webmem.h): over it, the next
 * top-level navigation ends the WebProcess and loads the address in a new
 * one. memRestartURI is set from then until the new WebProcess commits.
 * "Restart page" in Settings does the same for the page shown
 * (settingsRestart), so that a new WebProcess reads child.env. */
static char* memRestartURI;
static gboolean memRestarting;
static gboolean settingsRestart;
/* The address the restart loads (until it commits) and how often its new
 * WebProcess ended before that (a failed launch). */
static char* restartTargetURI;
static int restartFailures;

static gboolean memRestart(gpointer data)
{
    (void)data;
    if (!webView || !memRestartURI)
        return G_SOURCE_REMOVE;
    memRestarting = TRUE;
    ps5wk_vr_stop(FALSE, "WebProcess restart");
    /* Hidden live tabs share the WebProcess: their pages go first. */
    ps5wk_browser_discard_hidden("the WebProcess restarts");
    /* No provisional load left for WebKit to continue in a process of its
     * own (it launched one that the load below then didn't use). */
    webkit_web_view_stop_loading(webView);
    webkit_web_view_terminate_web_process(webView); /* web-process-terminated, then the load below */
    ps5wk_settings_applied(PS5WK_SETTINGS_PAGE);
    spike_log("[mem] WebProcess ended (%s); loading %s in a new one", settingsRestart ? "Settings: restart page" : "memory limit", memRestartURI);
    char* uri = memRestartURI;
    memRestartURI = NULL;
    g_free(restartTargetURI);
    restartTargetURI = g_strdup(uri);
    restartFailures = 0;
    webkit_web_view_load_uri(webView, uri);
    g_free(uri);
    return G_SOURCE_REMOVE;
}

/* What is under the pointer: a field that gets focus right after a click
 * opens the system keyboard only when the click was on an editable node, so
 * a button whose click handler focuses a field doesn't reopen it
 * (wpe_display_ps5_set_pointer_over_editable). WebKit hit tests on every
 * pointer move, and the display sends one at the pointer before each click,
 * so the latest result is what the click lands on. */
#define HOVER_LINK_KEY "ps5wk-hover-link"

/* The http(s) link under the pointer in the page shown (in any of its
 * frames), NULL for none: what X held opens in a new tab (browserui.c).
 * Kept with each view, since a view coming back reports nothing until what
 * is under the pointer changes. */
const char* ps5wk_hover_link(void)
{
    return webView ? g_object_get_data(G_OBJECT(webView), HOVER_LINK_KEY) : NULL;
}

static void onMouseTargetChanged(WebKitWebView* view, WebKitHitTestResult* hit, guint modifiers, gpointer data)
{
    (void)modifiers;
    (void)data;
    const char* link = webkit_hit_test_result_context_is_link(hit) ? webkit_hit_test_result_get_link_uri(hit) : NULL;
    if (link && strncmp(link, "http://", 7) && strncmp(link, "https://", 8))
        link = NULL; /* javascript:, mailto:, ...: only a click means anything */
    g_object_set_data_full(G_OBJECT(view), HOVER_LINK_KEY, g_strdup(link), g_free);
    if (view != webView)
        return;
    wpe_display_ps5_set_pointer_over_editable(WPE_DISPLAY_PS5(display), webkit_hit_test_result_context_is_editable(hit));
    wpe_display_ps5_set_pointer_over_link(WPE_DISPLAY_PS5(display), link != NULL);
}

static void crashNoteLoadStarted(void); /* onWebProcessTerminated's, below */

static void onLoadChanged(WebKitWebView* view, WebKitLoadEvent event, gpointer data)
{
    (void)data;
    static const char* names[] = { "started", "redirected", "committed", "finished" };
    if (view != webView) {
        /* A hidden live tab (browserui.c): nothing here is about it. */
        spike_log("load %s (hidden tab): %s", names[event], webkit_web_view_get_uri(view));
        ps5wk_browser_load_changed(view, event);
        return;
    }
    spike_log("load %s: %s", names[event], webkit_web_view_get_uri(view));
    if (event == WEBKIT_LOAD_STARTED)
        crashNoteLoadStarted();
    /* Tabs, history, the address bar (browserui.c). */
    ps5wk_browser_load_changed(view, event);
    /* The ad blocker's filter on or off for this page (allowed sites). */
    if (event != WEBKIT_LOAD_FINISHED)
        ps5wk_adblock_navigation(webkit_web_view_get_uri(view));
    /* A new page: no pop-up blocked on it yet (popups.c). */
    if (event == WEBKIT_LOAD_COMMITTED)
        ps5wk_popups_page(webkit_web_view_get_uri(view));
    int webPid = 0;
    double committed = 0, limit = 0;
    if (event == WEBKIT_LOAD_STARTED && !memRestartURI && !memRestarting && !windDownStart && webkit_web_view_get_uri(view)
        && ps5wk_webmem_over(&webPid, &committed, &limit)) {
        spike_log("[mem] WebProcess (pid %d) has %.0f MB of libpas memory committed, limit %.0f MB (PS5WK_MEM_RESTART_MB): restarting it for %s",
            webPid, committed, limit, webkit_web_view_get_uri(view));
        ps5wk_webmem_forget();
        memRestartURI = g_strdup(webkit_web_view_get_uri(view));
        g_idle_add(memRestart, NULL);
        return;
    }
    if (event == WEBKIT_LOAD_COMMITTED && memRestarting) {
        memRestarting = FALSE;
        g_clear_pointer(&restartTargetURI, g_free);
        if (settingsRestart) {
            settingsRestart = FALSE;
            SPIKE_PASS("page-restart", "new WebProcess committed %s", webkit_web_view_get_uri(view));
            GDateTime* now = g_date_time_new_now_local();
            char* time = g_date_time_format(now, "%H:%M:%S");
            ps5wk_settings_set_status("The page restarted at %s with the settings on disk.", time);
            g_free(time);
            g_date_time_unref(now);
        } else
            SPIKE_PASS("mem-restart", "new WebProcess committed %s", webkit_web_view_get_uri(view));
    }
    if (event == WEBKIT_LOAD_COMMITTED) {
        ps5wk_vr_stop(FALSE, "another page");
        setShownURI(webkit_web_view_get_uri(view));
        ps5wk_gamepad_page(view, webkit_web_view_get_uri(view)); /* the site's gamepad mode */
    }
    if (event == WEBKIT_LOAD_FINISHED) {
        const char* title = webkit_web_view_get_title(view) ? webkit_web_view_get_title(view) : "";
        SPIKE_PASS("load", "%s \"%s\" (%.1f s after start)", webkit_web_view_get_uri(view), title, (g_get_monotonic_time() - loadStart) / 1e6);
        memLog("load finished");
#ifdef PS5WK_DEBUG_BUILD
        if (!testURLs)
            g_timeout_add(2000, shotAfterLoad, (gpointer) "loaded");
        char detail[300];
        snprintf(detail, sizeof detail, "title \"%s\"", title);
        testURLFinished(TRUE, webkit_web_view_get_uri(view), detail);
#endif
    }
}

static gboolean onLoadFailed(WebKitWebView* view, WebKitLoadEvent event, const char* uri, GError* error, gpointer data)
{
    (void)event;
    (void)data;
    if (view != webView)
        return FALSE;
    if (memRestartURI || memRestarting) {
        spike_log("[mem] load of %s ended by the WebProcess restart (%s)", uri, error->message);
        return FALSE;
    }
    SPIKE_FAIL("load", "%s: %s", uri, error->message);
#ifdef PS5WK_DEBUG_BUILD
    testURLFinished(FALSE, uri, error->message);
#endif
    return FALSE;
}

static gboolean memTimer(gpointer data)
{
    (void)data;
    memLog("every 60 s");
    return G_SOURCE_CONTINUE;
}

/* A page whose WebProcess keeps crashing would reload forever: after the
 * second crash on the same address with no navigation in between but the
 * browser's own reload, or within 30 s whatever came between, show an error
 * page instead. 30 s alone let a page that took longer to crash reload
 * without end (2026-11-26), under the 6-in-2-minutes cap. */
static char* lastCrashURI;
static gint64 lastCrashTime;
static gboolean crashReloadPending; /* the reload below has not started yet */
static gboolean navigatedSinceCrash; /* a load started since that was not that reload */

/* onLoadChanged: a load of the page shown started. */
static void crashNoteLoadStarted(void)
{
    if (crashReloadPending)
        crashReloadPending = FALSE;
    else
        navigatedSinceCrash = TRUE;
}

static void onWebProcessTerminated(WebKitWebView* view, WebKitWebProcessTerminationReason reason, gpointer data)
{
    (void)data;
    const char* uri = webkit_web_view_get_uri(view);
    gint64 now = g_get_monotonic_time();
    ps5wk_vr_stop(FALSE, "the page's process ended");
    if (windDownStart) {
        /* The wind-down ended it: a reload here started another 130 MB
         * upload to elfldr just before the SIGKILL, and a title killed
         * mid-upload leaves a payload that never ends (CONSOLE-HEALTH.md). */
        spike_log("wind-down: the WebProcess ended (reason %d); no reload", reason);
        return;
    }
    /* The one WebProcess serves every tab: a hidden live tab goes back to
     * its record (browserui.c), only the shown page reloads. */
    if (ps5wk_browser_view_terminated(view)) {
        spike_log("[tabs] a hidden tab's page ended with the WebProcess (reason %d)", reason);
        return;
    }
    /* Any page, any reason but ours: more than 6 ends in 2 minutes is a
     * WebProcess that dies at start (2026-11-02: ~80 crashed in a row, the
     * error page's process crashing too, until the title was killed in the
     * middle of a launch). Stop launching; the page stays as it is. */
    static gint64 recentEnds[6];
    static unsigned recentEndCount;
    if (reason != WEBKIT_WEB_PROCESS_TERMINATED_BY_API) {
        gint64 oldest = recentEnds[recentEndCount % G_N_ELEMENTS(recentEnds)];
        recentEnds[recentEndCount++ % G_N_ELEMENTS(recentEnds)] = now;
        if (recentEndCount > G_N_ELEMENTS(recentEnds) && now - oldest < 120 * G_USEC_PER_SEC) {
            SPIKE_FAIL("webprocess", "terminated (reason %d), the %u. time, %u times in %.0f s: not starting another (restart the browser)",
                reason, recentEndCount, (unsigned)G_N_ELEMENTS(recentEnds) + 1, (now - oldest) / 1e6);
            return;
        }
    }
    if (memRestarting && reason == WEBKIT_WEB_PROCESS_TERMINATED_BY_API) {
        spike_log("[mem] WebProcess restart: the old one is gone");
        return;
    }
    gboolean again = uri && lastCrashURI && !strcmp(uri, lastCrashURI)
        && (!navigatedSinceCrash || now - lastCrashTime < 30 * G_USEC_PER_SEC);
    g_free(lastCrashURI);
    lastCrashURI = g_strdup(uri ? uri : "");
    lastCrashTime = now;
    navigatedSinceCrash = FALSE;
    crashReloadPending = FALSE;
    ps5wk_settings_applied(PS5WK_SETTINGS_PAGE); /* the next WebProcess reads child.env */
    if (memRestarting && restartTargetURI && ++restartFailures <= 3) {
        /* The new WebProcess of a restart ended before the page committed
         * (its launch failed: WPEProcessManagerPS5 then closes its IPC
         * socket). Nothing committed to reload: load the address again. */
        SPIKE_FAIL("webprocess", "the restarted page's process ended before its first load (reason %d, %d. time); loading %s in another",
            reason, restartFailures, restartTargetURI);
        char* address = g_strdup(restartTargetURI);
        webkit_web_view_load_uri(view, address);
        g_free(address);
        return;
    }
    if (memRestarting && restartTargetURI) {
        /* Three new processes in a row did not start: the error page. */
        g_free(lastCrashURI);
        lastCrashURI = g_strdup(restartTargetURI);
        again = TRUE;
    }
    if (!again) {
        SPIKE_FAIL("webprocess", "terminated (reason %d); reloading", reason);
        crashReloadPending = TRUE;
        webkit_web_view_reload(view);
        return;
    }
    memRestarting = FALSE; /* the error page below is not the restarted page */
    settingsRestart = FALSE;
    g_clear_pointer(&restartTargetURI, g_free);
    SPIKE_FAIL("webprocess", "terminated (reason %d) again on %s (the second crash with no navigation between, or within 30 s); showing an error page",
        reason, lastCrashURI);
    char* escaped = g_markup_escape_text(lastCrashURI, -1);
    char* html = g_strdup_printf("<!doctype html><html><head><meta charset=\"utf-8\"><title>Page crashed</title>"
        "<style>body{font-family:sans-serif;background:#01001a;color:#f4f2ff;margin:64px;font-size:24px}"
        "a{color:#c7a8ff}a:focus{outline:3px solid #ff5cd6;outline-offset:4px}code{color:#b9b5e0;word-break:break-all}</style></head><body>"
        "<h1>This page keeps crashing</h1><p>The browser stopped reloading it after two crashes.</p>"
        "<p><code>%s</code></p><p><a href=\"%s\">Try again</a></p>"
        "<p>O goes back; L3 opens the home page.</p></body></html>", escaped, escaped);
    /* No link to the start page: a page with a site's address can't open
     * file: or parallax: pages (parallaxSchemeInit), so L3 it is. */
    /* Not a failed load of the page itself, so Back still works. */
    webkit_web_view_load_alternate_html(view, html, lastCrashURI, NULL);
    g_free(html);
    g_free(escaped);
    /* The error page itself must not count as the page crashing again. */
    lastCrashTime = 0;
    navigatedSinceCrash = TRUE;
}

char* ps5wk_home_url(void)
{
    return homeURL();
}

/* □ on the menu's Home button (browserui.c), for the page shown (current):
 * PS5WK_HOME_SET makes it the home page; PS5WK_HOME_RESET goes back to the
 * start page (the page shown is the home page already, or is the start
 * page); PS5WK_HOME_NONE: nothing (Settings, the gamepad page, a page that
 * isn't http(s), the start page as home). Never in private browsing: its
 * pages leave nothing behind. apply: do it, and *message says so for the
 * TV. The setting is Settings' Home page (settings.c, home-url.txt). */
int ps5wk_home_square(const char* current, gboolean apply, char** message)
{
    if (message)
        *message = NULL;
    if (ps5wk_browser_private()) {
        if (apply && message)
            *message = g_strdup("Not in private browsing: its pages leave nothing behind");
        return PS5WK_HOME_NONE;
    }
    char* home = homeURL();
    gboolean custom = strcmp(home, PS5WK_HOME_URL) != 0;
    gboolean start = current && !strcmp(current, PS5WK_START_URL);
    const char* error = NULL;
    char* uri = current && *current && !g_str_has_prefix(current, "parallax:") ? pushNormalize(current, &error) : NULL;
    int action = uri && strcmp(uri, home) ? PS5WK_HOME_SET : custom && (start || uri) ? PS5WK_HOME_RESET : PS5WK_HOME_NONE;
    g_free(home);
    if (apply && action != PS5WK_HOME_NONE) {
        char* escaped = action == PS5WK_HOME_SET ? g_uri_escape_string(uri, NULL, FALSE) : NULL;
        char* body = g_strdup_printf("home_url=%s", escaped ? escaped : "");
        char* result = NULL;
        int changed = 0;
        gboolean ok = ps5wk_settings_update(body, FALSE, &result, &changed);
        spike_log("browser: home page %s%s", ok ? (action == PS5WK_HOME_SET ? "set from the menu" : "back to the start page") : "not saved: ",
            ok ? "" : result ? result : "?");
        if (message) {
            if (!ok)
                *message = g_strdup_printf("Home page not saved: %s", result ? result : "?");
            else if (action == PS5WK_HOME_SET) {
                GUri* parsed = g_uri_parse(uri, G_URI_FLAGS_ENCODED | G_URI_FLAGS_PARSE_RELAXED, NULL);
                const char* host = parsed ? g_uri_get_host(parsed) : NULL;
                *message = g_strdup_printf("Home page: %s", host && *host ? host : uri);
                if (parsed)
                    g_uri_unref(parsed);
            } else
                *message = g_strdup("Home page: the start page again");
        }
        g_free(result);
        g_free(body);
        g_free(escaped);
    }
    g_free(uri);
    return action;
}

static char* homeURL(void)
{
    gchar* contents = NULL;
    char* path = g_build_filename(ps5wk_profile_dir(), "home-url.txt", NULL); /* settings.c: the user's */
    gboolean found = g_file_get_contents(path, &contents, NULL, NULL);
    g_free(path);
    if (found) {
        g_strstrip(contents);
        /* The start page was a file: page before parallax://start. */
        if (*contents && strcmp(contents, PS5WK_LEGACY_START_URL))
            return contents;
        g_free(contents);
    }
    return g_strdup(PS5WK_HOME_URL);
}

static int fileExists(const char* path);

/* ---- Send a link from another device (README: "Send a link from another
 * device") ----
 * A small HTTP server on TCP PS5WK_PUSH_PORT, on its own thread:
 *   GET /open?url=<encoded>, POST /open (body: the URL, or url=<encoded>)
 *       load it here; "OK loading <url>" (JSON for Accept: application/json,
 *       a "Sent" page for browsers, which closes itself in a pop-up)
 *   GET /?url=<encoded>  the same, for the bookmarklet's pop-up
 *   GET /                a page to type a link into, and the bookmarklet
 *   GET /status          {"ok":true,"uri":"<the page shown>"}, the PIN as for
 *       /open; "uri" empty and "private":true while private browsing
 *   POST /cookies        Netscape cookies.txt lines (tools/ps5open --cookies,
 *       from Chrome) added to the cookie store; only with a PIN or a cookie
 *       key set up (neither: refused). The PIN as for /open. Knob:
 *       /data/ps5webkit/push-cookie-key.txt: a key the X-PS5-Key header must
 *       match too (an empty or unreadable key file refuses every import)
 *   GET /settings, GET /settings.json, POST /settings, POST /restart,
 *       POST /clear  the settings page and its API (settingsServe below)
 *   GET /search.json  (parallax:// pages only) {"url": the search engine's
 *       URL from Settings, the words go after it}
 *   GET /link.json  (parallax:// pages only) this server's address on the
 *       LAN now, for the start page's and Settings' QR code: {"localOnly",
 *       "pin", "pinCode", "url", "qr": rows of "0"/"1"}; no url without
 *       an address or with push-off. The QR code has ?pin= in it
 *   GET /logo.png   Parallax's logo (/app0/ui), for these pages
 *   POST /login     pin=, next=: signing in (pushLoginPage), see "Signing
 *       in" at pushRoute
 *   GET /downloads/<name>  a finished download (only names in the list,
 *       inside /data/ps5webkit/downloads), with Range support, streamed on
 *       a thread of its own (the server goes on answering); the PIN as for
 *       /open. GET /downloads.json: the finished downloads
 * The control socket takes "open <url>" too. Bare hosts get https://, other
 * words a search; only http, https and file:///data/ps5webkit/ URLs load.
 * Loading a page also leaves View in VR (onLoadChanged).
 * Who may ask: every request's Host must be this PS5's address or a local
 * name, and one with an Origin must come from a page served here (pushRoute).
 * 127.0.0.1 is trusted for nothing: web pages in this browser reach it too.
 * No CORS headers. The browser's own pages are parallax:// (below), which
 * calls the same routes without the PIN.
 * Knobs: /data/ps5webkit/push-off (a file): no server (Settings still
 * opens on the PS5, as parallax://settings; the LAN can't reach it).
 * /data/ps5webkit/push-pin.txt: a PIN that requests must carry (pin=...,
 * or the sign-in cookie a phone or computer gets for it).
 * A request is read within 3 s and 64 KB, one at a time: a slow or
 * oversized client gets an error, never a stuck title. Only /browser waits
 * for the main loop (up to 3 s). */
#define PS5WK_PUSH_PORT 9040
#define PS5WK_PUSH_MAX 65536 /* a site's cookies fit */
#define PS5WK_COOKIE_KEY "/data/ps5webkit/push-cookie-key.txt"
#define PS5WK_PENDING_URL "/data/ps5webkit/open-url.txt"

static GMutex shownLock;
static char* shownURI; /* the committed page, for /status (any thread) */
static char* settingsReturnURI; /* the page R3 left for Settings (shownLock) */
static char* pushPIN;
/* The sign-in cookie's value for pushPIN: "" none (sessionUpdate). */
static char pushSession[72];
static void ps5wk_push_reload_pin(void);
static gboolean pinLocked(const char* from);
static void pinWrong(const char* from);
static gboolean pushLocalOnly; /* push-off: 127.0.0.1 only */
static WebKitCookieManager* cookieManager;

static void setShownURI(const char* uri)
{
    g_mutex_lock(&shownLock);
    g_free(shownURI);
    shownURI = g_strdup(uri ? uri : "");
    g_mutex_unlock(&shownLock);
}

static char* copyShownURI(void)
{
    g_mutex_lock(&shownLock);
    char* uri = g_strdup(shownURI ? shownURI : "");
    g_mutex_unlock(&shownLock);
    return uri;
}

/* Any thread. A new URI to load, or NULL and *error. */
static char* pushNormalize(const char* text, const char** error)
{
    char* input = g_strstrip(g_strdup(text ? text : ""));
    char* uri = NULL;
    *error = NULL;
    if (!*input)
        *error = "no URL";
    else if (strlen(input) > 8000)
        *error = "URL too long";
    for (const char* p = input; !*error && *p; p++) {
        if ((unsigned char)*p < 0x20 || *p == 0x7f)
            *error = "control characters in the URL";
    }
    if (!*error)
        uri = uriFromInput(input);
    g_free(input);
    if (!uri) {
        if (!*error)
            *error = "no URL";
        return NULL;
    }
    if (strstr(uri, "://") && strchr(uri, ' ')) { /* pasted with spaces */
        GString* fixed = g_string_new(NULL);
        for (const char* p = uri; *p; p++) {
            if (*p == ' ')
                g_string_append(fixed, "%20");
            else
                g_string_append_c(fixed, *p);
        }
        g_free(uri);
        uri = g_string_free(fixed, FALSE);
    }
    if (!g_ascii_strncasecmp(uri, "http://", 7) || !g_ascii_strncasecmp(uri, "https://", 8)) {
        GUri* parsed = g_uri_parse(uri, G_URI_FLAGS_ENCODED | G_URI_FLAGS_PARSE_RELAXED, NULL);
        if (!parsed || !g_uri_get_host(parsed) || !*g_uri_get_host(parsed))
            *error = "not a valid http(s) URL";
        if (parsed)
            g_uri_unref(parsed);
    } else if (!strncmp(uri, "file:///data/ps5webkit/", 23)) {
        if (strstr(uri, "..") || strcasestr(uri, "%2e"))
            *error = "no .. in file URLs";
    } else {
        *error = "only http, https and file:///data/ps5webkit/ URLs";
    }
    if (*error) {
        g_free(uri);
        return NULL;
    }
    return uri;
}

static gboolean pushOpenOnMain(gpointer data)
{
    const char* uri = data;
    if (!webView || windDownStart)
        return G_SOURCE_REMOVE;
    if (ps5wk_vr_active())
        ps5wk_vr_stop(FALSE, "a link was sent");
    ps5wk_browser_close_menu();
    spike_log("push: loading %s", uri);
    loadStart = g_get_monotonic_time();
    webkit_web_view_load_uri(webView, uri);
    return G_SOURCE_REMOVE;
}

/* Any thread: check text and load it on the main loop. NULL and *uriOut
 * (free it) when it is on its way, else the reason. */
static const char* pushRequest(const char* text, const char* from, char** uriOut)
{
    const char* error = NULL;
    *uriOut = NULL;
    if (windDownStart)
        return "the browser is closing";
    char* uri = pushNormalize(text, &error);
    if (!uri) {
        spike_log("push from %s refused (%s): %.200s", from, error, text ? text : "");
        return error;
    }
    spike_log("push from %s: %s", from, uri);
    *uriOut = g_strdup(uri);
    g_idle_add_full(G_PRIORITY_DEFAULT, pushOpenOnMain, uri, g_free);
    return NULL;
}

static void cookieAdded(GObject* manager, GAsyncResult* result, gpointer data)
{
    char* name = data;
    GError* error = NULL;
    if (!webkit_cookie_manager_add_cookie_finish(WEBKIT_COOKIE_MANAGER(manager), result, &error)) {
        spike_log("push: cookie %s not added: %s", name, error ? error->message : "?");
        g_clear_error(&error);
    }
    g_free(name);
}

static gboolean pushCookiesOnMain(gpointer data)
{
    GPtrArray* cookies = data;
    for (guint i = 0; cookieManager && i < cookies->len; i++) {
        SoupCookie* cookie = g_ptr_array_index(cookies, i);
        webkit_cookie_manager_add_cookie(cookieManager, cookie, NULL, cookieAdded,
            g_strdup_printf("%s on %s", soup_cookie_get_name(cookie), soup_cookie_get_domain(cookie)));
    }
    return G_SOURCE_REMOVE;
}

/* Any thread: cookies.txt lines (domain, subdomains flag, path, secure,
 * expiry in Unix seconds or 0 for a session cookie, name, value, and
 * optionally SameSite None/Lax/Strict; "#HttpOnly_" before the domain) to
 * the cookie store, on the main loop. The number queued; *domains: the
 * distinct domains, for the log. */
static unsigned pushCookies(const char* text, char** domains)
{
    GPtrArray* cookies = g_ptr_array_new_with_free_func((GDestroyNotify)soup_cookie_free);
    GString* seen = g_string_new(NULL);
    char** lines = g_strsplit(text, "\n", -1);
    for (char** line = lines; *line; line++) {
        g_strchomp(*line);
        gboolean httpOnly = g_str_has_prefix(*line, "#HttpOnly_");
        const char* entry = httpOnly ? *line + 10 : *line;
        if (!*entry || *entry == '#')
            continue;
        char** f = g_strsplit(entry, "\t", 9);
        guint n = g_strv_length(f);
        if (n >= 7 && *f[0] && *f[5]) {
            gint64 expires = g_ascii_strtoll(f[4], NULL, 10);
            gint64 now = g_get_real_time() / G_USEC_PER_SEC;
            if (!expires || expires > now) {
                SoupCookie* cookie = soup_cookie_new(f[5], f[6], f[0], *f[2] ? f[2] : "/", -1);
                soup_cookie_set_secure(cookie, !g_ascii_strcasecmp(f[3], "TRUE"));
                soup_cookie_set_http_only(cookie, httpOnly);
                if (expires) {
                    GDateTime* when = g_date_time_new_from_unix_utc(expires);
                    soup_cookie_set_expires(cookie, when);
                    g_date_time_unref(when);
                }
                if (n >= 8)
                    soup_cookie_set_same_site_policy(cookie, !g_ascii_strcasecmp(f[7], "Strict") ? SOUP_SAME_SITE_POLICY_STRICT
                        : !g_ascii_strcasecmp(f[7], "Lax") ? SOUP_SAME_SITE_POLICY_LAX : SOUP_SAME_SITE_POLICY_NONE);
                g_ptr_array_add(cookies, cookie);
                char* key = g_strdup_printf(" %s ", f[0]);
                if (!strstr(seen->str, key) && seen->len < 400)
                    g_string_append_printf(seen, "%s%s", seen->len ? "" : " ", key + 1);
                g_free(key);
            }
        }
        g_strfreev(f);
    }
    g_strfreev(lines);
    unsigned count = cookies->len;
    *domains = g_strstrip(g_string_free(seen, FALSE));
    if (count)
        g_idle_add_full(G_PRIORITY_DEFAULT, pushCookiesOnMain, cookies, (GDestroyNotify)g_ptr_array_unref);
    else
        g_ptr_array_unref(cookies);
    return count;
}

/* The start page address: a launch argument with "://" (tools/launch.sh
 * PPSA99207 <url>), else PS5WK_PENDING_URL (tools/ps5open puts long URLs
 * there before launching; read once, deleted, ignored after 10 minutes). */
static char* startURLFromLaunch(int argc, char** argv)
{
    /* Read and delete the file in any case, so that it can't open later. */
    gchar* contents = NULL;
    gboolean stale = FALSE;
    if (g_file_get_contents(PS5WK_PENDING_URL, &contents, NULL, NULL)) {
        struct stat st;
        stale = !stat(PS5WK_PENDING_URL, &st) && st.st_mtime > 1000000000 && time(NULL) - st.st_mtime > 600;
        unlink(PS5WK_PENDING_URL);
    }
    for (int i = 0; argv && i < argc; i++) {
        spike_log("launch argument %d: %.300s", i, argv[i] ? argv[i] : "(null)");
        if (argv[i] && strstr(argv[i], "://")) {
            const char* error = NULL;
            char* uri = pushNormalize(argv[i], &error);
            if (uri) {
                g_free(contents);
                return uri;
            }
            spike_log("launch argument %d refused: %s", i, error);
        }
    }
    if (!contents)
        return NULL;
    char* uri = NULL;
    const char* error = NULL;
    if (stale)
        spike_log("%s: older than 10 minutes, ignored", PS5WK_PENDING_URL);
    else if (!(uri = pushNormalize(contents, &error)))
        spike_log("%s refused: %s", PS5WK_PENDING_URL, error);
    else
        spike_log("start URL from %s", PS5WK_PENDING_URL);
    g_free(contents);
    return uri;
}

/* application/x-www-form-urlencoded value of key, or NULL. */
static char* formValue(const char* form, const char* key)
{
    size_t keyLength = strlen(key);
    for (const char* p = form; p && *p;) {
        size_t length = strcspn(p, "&");
        if (length > keyLength && !strncmp(p, key, keyLength) && p[keyLength] == '=') {
            char* raw = g_strndup(p + keyLength + 1, length - keyLength - 1);
            for (char* c = raw; *c; c++) {
                if (*c == '+')
                    *c = ' ';
            }
            char* value = g_uri_unescape_string(raw, NULL);
            g_free(raw);
            return value;
        }
        p += length;
        if (*p)
            p++;
    }
    return NULL;
}

static char* jsonString(const char* s)
{
    GString* out = g_string_new("\"");
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (*p == '"' || *p == '\\')
            g_string_append_printf(out, "\\%c", *p);
        else if (*p < 0x20)
            g_string_append_printf(out, "\\u%04x", *p);
        else
            g_string_append_c(out, (char)*p);
    }
    g_string_append_c(out, '"');
    return g_string_free(out, FALSE);
}

/* Where a reply goes: an HTTP client of the link server (fd), or one of the
 * browser's own parallax:// pages (fd -1: the reply is kept for the URI
 * scheme request, see "parallax://" below). */
typedef struct {
    int fd;
    int status;
    char* type;
    GBytes* body;
    /* Another device that gave the PIN (or the cookie): replies give it the
     * sign-in cookie when the one it sent isn't today's (pushReplyTo). */
    gboolean authed;
    char sessionSent[72];
} PushOut;

static void pushKeep(PushOut* client, int status, const char* type, const char* data, size_t length)
{
    client->status = status;
    g_free(client->type);
    client->type = g_strdup(type);
    if (client->body)
        g_bytes_unref(client->body);
    client->body = g_bytes_new(data ? data : "", data ? length : 0);
}

/* No CORS headers on anything: no other site's page may read a reply (the
 * PS5's own pages are parallax://, phones use pages served from here). */
static void pushReplyTo(PushOut* client, int status, const char* type, const char* location, const char* body)
{
    size_t length = body ? strlen(body) : 0;
    if (client->fd < 0) {
        pushKeep(client, status, type, body, length);
        return;
    }
    const char* reason = status == 200 ? "OK" : status == 204 ? "No Content" : status == 303 ? "See Other" : status == 400 ? "Bad Request"
        : status == 403 ? "Forbidden" : status == 404 ? "Not Found" : status == 405 ? "Method Not Allowed"
        : status == 408 ? "Request Timeout" : status == 409 ? "Conflict" : status == 413 ? "Payload Too Large" : "Service Unavailable";
    /* Signed in: the cookie, a year long, for this server's pages only
     * (HttpOnly; SameSite=Strict: no other site's request carries it). A new
     * PIN makes a new one, sent with the reply that changed it. */
    char* cookie = client->authed && pushSession[0] && strcmp(client->sessionSent, pushSession)
        ? g_strdup_printf("Set-Cookie: parallax_session=%s; Path=/; Max-Age=31536000; HttpOnly; SameSite=Strict\r\n", pushSession)
        : g_strdup("");
    char* head = g_strdup_printf("HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s%s%s%s"
        "Cache-Control: no-store\r\nX-Frame-Options: DENY\r\nConnection: close\r\n\r\n", status, reason, type, length,
        location ? "Location: " : "", location ? location : "", location ? "\r\n" : "", cookie);
    g_free(cookie);
    send(client->fd, head, strlen(head), 0);
    if (length)
        send(client->fd, body, length, 0);
    g_free(head);
}

static void pushReply(PushOut* client, int status, const char* type, const char* body)
{
    pushReplyTo(client, status, type, NULL, body);
}

/* Sends a file's bytes (the logo). */
static void pushReplyBytes(PushOut* client, const char* type, const char* data, size_t length)
{
    if (client->fd < 0) {
        pushKeep(client, 200, type, data, length);
        return;
    }
    char* head = g_strdup_printf("HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: max-age=3600\r\nConnection: close\r\n\r\n", type, length);
    send(client->fd, head, strlen(head), 0);
    for (size_t sent = 0; sent < length;) {
        ssize_t n = send(client->fd, data + sent, length - sent, 0);
        if (n <= 0)
            break;
        sent += (size_t)n;
    }
    g_free(head);
}

/* This PS5's address on the LAN: the source address of a route out (a
 * UDP socket connected to a public address sends nothing), else the
 * address the last LAN request came to. Push thread. */
static char pushLastLocal[INET_ADDRSTRLEN];

static gboolean lanAddress(char* out, size_t size)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        struct sockaddr_in to, local;
        memset(&to, 0, sizeof to);
        to.sin_family = AF_INET;
        to.sin_port = htons(53);
        to.sin_addr.s_addr = htonl(0x08080808);
        socklen_t length = sizeof local;
        gboolean ok = !connect(fd, (struct sockaddr*)&to, sizeof to) && !getsockname(fd, (struct sockaddr*)&local, &length)
            && local.sin_addr.s_addr != htonl(INADDR_ANY) && local.sin_addr.s_addr != htonl(INADDR_LOOPBACK)
            && inet_ntop(AF_INET, &local.sin_addr, out, (socklen_t)size);
        close(fd);
        if (ok)
            return TRUE;
    }
    if (*pushLastLocal) {
        g_strlcpy(out, pushLastLocal, size);
        return TRUE;
    }
    return FALSE;
}

/* ,"<urlKey>":"<url>","<qrKey>":[its QR code's rows, "0"/"1" strings]. The
 * code has the PIN in it (?pin=), so scanning it needs no typing; the PIN
 * only goes to the PS5's own pages (/link.json is trusted only). */
static void appendQR(GString* out, const char* urlKey, const char* qrKey, const char* url, const char* pin)
{
    uint8_t modules[QR_MAX_SIZE * QR_MAX_SIZE];
    char* text = pin ? g_strdup_printf("%s?pin=%s", url, pin) : g_strdup(url);
    int size = qr_encode(text, strlen(text), modules);
    g_free(text);
    g_string_append_printf(out, ",\"%s\":\"%s\",\"%s\":[", urlKey, url, qrKey);
    for (int y = 0; y < size; y++) {
        g_string_append(out, y ? ",\"" : "\"");
        for (int x = 0; x < size; x++)
            g_string_append_c(out, modules[y * size + x] ? '1' : '0');
        g_string_append_c(out, '"');
    }
    g_string_append_c(out, ']');
}

/* What a phone needs to reach this server, with its QR code (see GET
 * /link.json). */
static char* linkJSON(void)
{
    GString* out = g_string_new(NULL);
    const char* pin = pushPIN; /* letters and digits only (Settings checks) */
    g_string_append_printf(out, "{\"localOnly\":%s,\"pin\":%s", pushLocalOnly ? "true" : "false", pin ? "true" : "false");
    if (pin)
        g_string_append_printf(out, ",\"pinCode\":\"%s\"", pin);
    char ip[INET_ADDRSTRLEN];
    if (!pushLocalOnly && lanAddress(ip, sizeof ip)) {
        char url[64];
        snprintf(url, sizeof url, "http://%s:%d/", ip, PS5WK_PUSH_PORT);
        appendQR(out, "url", "qr", url, pin);
    }
    g_string_append_c(out, '}');
    return g_string_free(out, FALSE);
}

/* The link server's pages (phones and computers): Parallax's palette, a
 * light variant by day, the dark one at night (the device's setting). */
static const char pushPageStyle[] =
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\"><link rel=\"icon\" href=\"/logo.png\">"
    "<script>if(location.hostname=='127.0.0.1'||location.hostname=='localhost')document.documentElement.className='tv'</script>"
    "<style>" PS5WK_UI_CSS
    ".send-page{max-width:40rem}"
    ".send form{display:flex;flex-wrap:wrap;gap:.6rem}.send input[name=url]{flex:1 1 100%}.send button{flex:1 1 9rem}"
    "#status{margin:.7rem 0 0;font-weight:600}#status:empty{display:none}"
    ".big{font-size:1.2rem;font-weight:600;margin:0 0 .3rem}"
    "a.bm{display:inline-flex;align-items:center;min-height:2.5rem;padding:.4rem 1.1rem;border:2px dashed var(--accent);border-radius:999px;"
    "color:var(--accent);text-decoration:none;font-weight:700}"
    ".brand{display:flex;align-items:center;gap:.6rem;margin:0 0 1rem;font-weight:700}.brand img{width:2rem;height:2rem}"
    "</style>";

/* the bookmarklet's pop-up has no room for the app bar: the logo instead */
static const char pushBrand[] =
    "<div class=\"brand\"><img src=\"/logo.png\" alt=\"\" onerror=\"this.remove()\">Parallax</div>";

/* The app bar (common/webui.h) first in a page's <body>; current: its tab. */
#define PUSH_NAV(current) "<script>" PS5WK_UI_NAV_JS "ps5Nav('" current "')</script>"

/* The page with the text box; host: what the bookmarklet calls. showShown:
 * the page the PS5 shows (with the PIN, and not while private). */
static char* pushIndexPage(const char* host, const char* pin, gboolean showShown)
{
    char* shown = showShown ? copyShownURI() : NULL;
    char* shownHTML = shown && *shown ? g_markup_escape_text(shown, -1) : NULL;
    char* showing = shownHTML ? g_strdup_printf("<p class=\"help\">Showing now: <code>%s</code></p>", shownHTML) : g_strdup("");
    char* pinPart = pin ? g_strdup_printf("+'&pin=%s'", pin) : g_strdup("");
    char* bookmarklet = g_strdup_printf("javascript:(function(){var u='http://%s/open?url='+encodeURIComponent(location.href)%s;"
        "var w=window.open(u,'ps5open','width=420,height=260');if(!w)location.href=u;})()", host, pinPart);
    char* bookmarkletHTML = g_markup_escape_text(bookmarklet, -1);
    char* page = g_strdup_printf("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>Send a link \u00b7 Parallax</title>%s</head><body>"
        PUSH_NAV("send") "<main><header><h1><span>Parallax Browser on the PS5</span>Send a link to the PS5</h1></header><div class=\"send-page\">"
        "<div class=\"card send\"><form id=\"f\" method=\"post\" action=\"/open\">"
        "<input name=\"url\" id=\"url\" placeholder=\"Address or search\" aria-label=\"Address or search\" autocapitalize=\"off\" autocorrect=\"off\""
        " spellcheck=\"false\" inputmode=\"url\" enterkeyhint=\"go\" required>"
        "<button class=\"primary\">Open on PS5</button></form><p id=\"status\" role=\"status\"></p>%s</div>"
        "<h2>Bookmarklet</h2><p class=\"help\">Drag this to the bookmarks bar, then click it on any page to open that page on the PS5:</p>"
        "<p><a class=\"bm\" href=\"%s\">Send to PS5</a></p>"
        "<p class=\"help\">From a terminal: <code>curl 'http://%s/open?url=example.com'</code></p></div>"
        "<script>var url=document.getElementById('url');if(matchMedia('(pointer:fine)').matches)url.focus();"
        "document.getElementById('f').onsubmit=function(e){e.preventDefault();var s=document.getElementById('status');"
        "s.textContent='Sending\u2026';fetch('/open',{method:'POST',headers:{'Accept':'application/json'},body:new URLSearchParams(new FormData(this))})"
        ".then(function(r){return r.json()}).then(function(j){s.textContent=j.ok?'Opening '+j.url:'Not sent: '+j.error})"
        ".catch(function(){s.textContent='The PS5 did not answer'})}</script></main></body></html>",
        pushPageStyle, showing, bookmarkletHTML, host);
    g_free(shown);
    g_free(shownHTML);
    g_free(showing);
    g_free(pinPart);
    g_free(bookmarklet);
    g_free(bookmarkletHTML);
    return page;
}

/* The bookmarklet's pop-up (420x260) and the form's answer without script. */
static char* pushResultPage(const char* uri, const char* error)
{
    char* text = g_markup_escape_text(uri ? uri : error, -1);
    char* page = g_strdup_printf("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>%s</title>%s"
        "<style>main{padding-top:16px}.brand{margin-bottom:12px}h1{margin-bottom:6px}</style></head><body><main>%s"
        "<h1>%s</h1><p><code>%s</code></p><p><a href=\"/\">Send another link</a></p>"
        "<script>if(%s&&window.opener)setTimeout(function(){window.close()},1200)</script></main></body></html>",
        uri ? "Sent to PS5" : "Not sent", pushPageStyle, pushBrand, uri ? "Opening on the PS5" : "Not sent", text, uri ? "true" : "false");
    g_free(text);
    return page;
}

/* The sign-in page, for a phone or computer while a PIN is set: next is
 * where it goes after (a path here, localPath), why "" or what went
 * wrong. A PIN of digits only gets the number pad. */
static char* pushLoginPage(const char* next, const char* why, gboolean digits)
{
    char* whyHTML = g_markup_escape_text(why ? why : "", -1);
    char* page = g_strdup_printf("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>Sign in \u00b7 Parallax</title>%s"
        "<style>.login{max-width:25rem;margin:0 auto;padding-top:max(2rem,12vh)}.login .brand{font-size:1.15rem;margin-bottom:1.4rem}"
        ".login .brand img{width:2.6rem;height:2.6rem}.login h1{font-size:1.5rem;margin:0 0 .4rem}"
        ".login form{display:flex;flex-direction:column;gap:.7rem;margin-top:1.1rem}.login input{font-size:1.25rem;letter-spacing:.12em}"
        ".login button{justify-content:center}#why{margin:.2rem 0 0;color:var(--warn);font-weight:600}#why:empty{display:none}</style>"
        "</head><body><main class=\"login\">%s<div class=\"card\"><h1>Enter the PIN</h1>"
        "<p class=\"help\">It\u2019s on the PS5: Settings, Phone and computer. Scanning the QR code there signs you in without it.</p>"
        "<form method=\"post\" action=\"/login\"><input type=\"hidden\" name=\"next\" value=\"%s\">"
        "<input name=\"pin\" type=\"password\" aria-label=\"PIN\" placeholder=\"PIN\" autocomplete=\"current-password\"%s required autofocus>"
        "<button class=\"primary\">Continue</button></form><p id=\"why\" role=\"alert\">%s</p></div>"
        "<p class=\"help\">This device stays signed in until the PIN changes.</p></main></body></html>",
        pushPageStyle, pushBrand, next, digits ? " inputmode=\"numeric\"" : "", whyHTML);
    g_free(whyHTML);
    return page;
}

/* A header's value (case-insensitive name), copied into out. */
static gboolean headerValue(const char* headers, const char* name, char* out, size_t size)
{
    size_t nameLength = strlen(name);
    for (const char* line = headers; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        if (!g_ascii_strncasecmp(line, name, nameLength) && line[nameLength] == ':') {
            const char* value = line + nameLength + 1;
            while (*value == ' ' || *value == '\t')
                value++;
            size_t length = strcspn(value, "\r\n");
            if (length >= size)
                length = size - 1;
            memcpy(out, value, length);
            out[length] = 0;
            return TRUE;
        }
    }
    return FALSE;
}

/* ---- Settings (README: "Settings"; the table is in settings.c) ----
 *   GET /settings        the page (the PS5 opens it with R3: toggleSettings)
 *   GET /settings.json   every setting: value, default, the value in use,
 *       what applies it ("page", "browser", "none"), whether it waits for
 *       that restart; the page shown; the last action's result
 *   POST /settings       JSON {"jit":"dfg","sound":false} or form fields
 *       jit=dfg&sound=0 (ids, or the child.env/file names); replies with
 *       the settings and "message"
 *   POST /restart?scope=page|browser   page: a new WebProcess for the page
 *       shown (reads child.env); browser: the title starts again
 *   POST /restart?scope=crash   test only: SIGKILL to the WebProcess, which
 *       then looks like a crash to WebKit (the page reloads as after one).
 *       With pages in the browser process there is none: a development
 *       build crashes the title 1 s later, a release says why not (409)
 *   POST /clear?what=cookies|cache|all WebKit's website data
 *   POST /adblock?do=update            the ad blocker's lists, now (adblock.c)
 *   POST /adblock?do=allow|block&site=<host>   ads allowed on a site (and
 *       its subdomains) or blocked there again; the page reloads if it is
 *       on that site
 *   POST /popups?do=allow|block&site=<host>   pop-ups without a press
 *       allowed on a site (and its subdomains) or blocked there again
 *       (popups.c); the page stays as it is
 * The PIN applies as for /open, except to the PS5's own parallax://settings.
 * No CORS headers, and requests with an Origin header must come from the
 * address they were sent to, by IP or a local name: other web pages
 * (a form posted from a site, DNS rebinding) can't change settings. */
#define PS5WK_TITLE_ID "PPSA99207"
#define PS5WK_LAUNCHER_PORT 9031

/* title_exit.c (titles only): a title ID there is launched again after the
 * SIGKILL that ends the title. */
extern char spike_title_relaunch[16] __attribute__((weak));

/* The running title's ID, from its own param.json: PPSA99207, or another
 * when the same build is packaged as a test title (PPSA99208). Restart browser starts this one again; with the fixed
 * PPSA99207 the restart helper refused to restart PPSA99208 ("PPSA99207 is
 * not pid N"). Updates keep PPSA99207: the release zip installs only there. */
static const char* ownTitleId(void)
{
    static char id[16];
    if (!id[0]) {
        char found[16] = PS5WK_TITLE_ID;
        gchar* text = NULL;
        if (g_file_get_contents("/app0/sce_sys/param.json", &text, NULL, NULL)) {
            const char* key = strstr(text, "\"titleId\"");
            const char* quote = key ? strchr(key + 9, '"') : NULL;
            if (quote && !strncmp(quote + 1, "PPSA", 4) && strspn(quote + 1, "PSA0123456789") == 9 && quote[10] == '"')
                snprintf(found, sizeof found, "%.9s", quote + 1);
        }
        g_free(text);
        memcpy(id, found, sizeof id);
    }
    return id;
}

static gboolean isSettingsURI(const char* uri)
{
    return uri && g_str_has_prefix(uri, PS5WK_SETTINGS_URL);
}

/* Main loop: opens Settings (in a browser page tab over the page, which
 * stays as it is), and from there goes back to the page. */
static void toggleSettings(void)
{
    if (ps5wk_vr_active() || windDownStart)
        return;
    const char* current = webkit_web_view_get_uri(webView);
    if (isSettingsURI(current)) {
        spike_log("settings: back to the page");
        if (ps5wk_browser_close_page())
            return;
        if (webkit_web_view_can_go_back(webView))
            webkit_web_view_go_back(webView);
        else {
            char* home = homeURL();
            webkit_web_view_load_uri(webView, home);
            g_free(home);
        }
        return;
    }
    /* From the mapping page, the page it was opened for stays the one to
     * come back to. */
    if (!(current && g_str_has_prefix(current, PS5WK_GAMEPAD_URL))) {
        g_mutex_lock(&shownLock);
        g_free(settingsReturnURI);
        settingsReturnURI = g_strdup(current && *current ? current : "");
        g_mutex_unlock(&shownLock);
    }
    /* A pop-up was blocked on this page: Settings opens where its site is
     * allowed them (the notice says "Options, then Settings"). */
    const char* page = ps5wk_popups_blocked_on(current) ? PS5WK_SETTINGS_URL "#ads/popSiteButton" : PS5WK_SETTINGS_URL;
    spike_log("settings: opening %s%s", page, pushLocalOnly ? " (link server on 127.0.0.1 only)" : "");
    loadStart = g_get_monotonic_time();
    if (!ps5wk_browser_open_page(page))
        webkit_web_view_load_uri(webView, page);
}

/* "Leave this page?" (a page's beforeunload handler): WPE's default
 * script-dialog handler shows nothing, and the dialog closes with its
 * default answer, "stay". A game that sets the handler once played
 * (nfsu2.xyz, 2026-11-24) then kept Reload, Home, Back, links and the
 * wind-down's about:blank from ever leaving it, with no word on screen. The
 * question comes only for a navigation the user asked for (WebKit asks it
 * only after the page had a user gesture), and the browser has no dialog to
 * put it in, so the answer is "leave". alert/confirm/prompt keep the
 * default (they return at once: alert done, confirm false, prompt null). */
static gboolean onScriptDialog(WebKitWebView* view, WebKitScriptDialog* dialog, gpointer data)
{
    (void)data;
    if (webkit_script_dialog_get_dialog_type(dialog) != WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM)
        return FALSE;
    webkit_script_dialog_confirm_set_confirmed(dialog, TRUE);
#ifdef PS5WK_DEBUG_BUILD
    spike_log("browser: %s asked to stay (beforeunload); leaving it", webkit_web_view_get_uri(view) ? webkit_web_view_get_uri(view) : "the page");
#else
    (void)view; /* a release logs no page addresses here (browserui.c LOG_ADDRESS) */
    spike_log("browser: the page asked to stay (beforeunload); leaving it");
#endif
    return TRUE;
}

/* A page's <input type=file> asked for a file. Files picks it (files.c
 * MODE_UPLOAD). One request at a time, and the page waits on it. A
 * multiple-file request gets one file; no type filter yet. UNTESTED: not
 * compiled or run (no WPE build in the sandbox). */
static WebKitFileChooserRequest* uploadRequest;

void ps5wk_upload_cancel(void)
{
    if (!uploadRequest)
        return;
    WebKitFileChooserRequest* request = uploadRequest;
    uploadRequest = NULL;
    webkit_file_chooser_request_cancel(request);
    g_object_unref(request);
    ps5wk_files_upload_end();
}

void ps5wk_upload_chosen(const char* path)
{
    if (!uploadRequest)
        return;
    if (!path) {
        ps5wk_upload_cancel();
        return;
    }
    WebKitFileChooserRequest* request = uploadRequest;
    uploadRequest = NULL;
    const char* const files[] = { path, NULL };
    webkit_file_chooser_request_select_files(request, files);
    g_object_unref(request);
}

static gboolean onRunFileChooser(WebKitWebView* view, WebKitFileChooserRequest* request, gpointer data)
{
    (void)data;
    ps5wk_upload_cancel(); /* a new request replaces the one waiting */
    if (view != webView || !ps5wk_browser_show_upload()) {
        webkit_file_chooser_request_cancel(request);
        return TRUE;
    }
    uploadRequest = g_object_ref(request);
    return TRUE;
}

/* Every tab's view gets these (browserui.c makes the views of live tabs). */
void ps5wk_connect_web_view(WebKitWebView* view)
{
    g_signal_connect(view, "script-dialog", G_CALLBACK(onScriptDialog), NULL);
    g_signal_connect(view, "run-file-chooser", G_CALLBACK(onRunFileChooser), NULL);
    g_signal_connect(webkit_web_view_get_wpe_view(view), "event", G_CALLBACK(onViewEvent), NULL);
    g_signal_connect(view, "load-changed", G_CALLBACK(onLoadChanged), NULL);
    g_signal_connect(view, "load-failed", G_CALLBACK(onLoadFailed), NULL);
    g_signal_connect(view, "web-process-terminated", G_CALLBACK(onWebProcessTerminated), NULL);
    g_signal_connect(view, "mouse-target-changed", G_CALLBACK(onMouseTargetChanged), NULL);
    ps5wk_adblock_connect_view(view); /* per-site cosmetic filters and scriptlets */
}

/* Another tab shown (browserui.c): everything here that acts on "the page"
 * follows its view. */
void ps5wk_set_active_web_view(WebKitWebView* view)
{
    webView = view;
    wpe_display_ps5_set_pointer_over_link(WPE_DISPLAY_PS5(display), ps5wk_hover_link() != NULL);
    ps5wk_adblock_set_web_view(view);
    ps5wk_vr_set_web_view(view);
    setShownURI(webkit_web_view_get_uri(view));
    ps5wk_gamepad_page(view, webkit_web_view_get_uri(view));
}

/* The browser menu's Settings button and links: Settings, unless shown. */
void ps5wk_open_settings(void)
{
    if (!isSettingsURI(webkit_web_view_get_uri(webView)))
        toggleSettings();
}

/* host: the Host header; origin: the Origin header or "". */
static gboolean settingsRequestAllowed(const char* host, const char* origin)
{
    if (!*host)
        return !*origin;
    char name[128];
    snprintf(name, sizeof name, "%s", host);
    name[strcspn(name, ":")] = 0;
    struct in_addr address;
    gboolean local = inet_pton(AF_INET, name, &address) == 1 || !g_ascii_strcasecmp(name, "localhost") || !strchr(name, '.');
    static const char* localSuffixes[] = { ".local", ".lan", ".home", ".internal", ".home.arpa" };
    for (unsigned i = 0; !local && i < G_N_ELEMENTS(localSuffixes); i++)
        local = g_str_has_suffix(name, localSuffixes[i]);
    if (!local)
        return FALSE;
    if (!*origin)
        return TRUE; /* curl, scripts */
    char expected[160];
    snprintf(expected, sizeof expected, "http://%s", host);
    return !g_ascii_strcasecmp(origin, expected);
}

static const char* restartBrowser(const char* from);

static gboolean restartPageOnMain(gpointer data)
{
    (void)data;
    if (!webView || windDownStart || memRestartURI || memRestarting)
        return G_SOURCE_REMOVE;
    /* Pages in the browser process: there is one in-title WebProcess per
     * browser run, and its settings are read when the browser starts, so a
     * page restart is a browser restart back to this page. */
    if (inTitleWeb) {
        const char* error = restartBrowser("a page restart");
        if (error)
            spike_log("settings: page restart: %s", error);
        return G_SOURCE_REMOVE;
    }
    const char* uri = webkit_web_view_get_uri(webView);
    memRestartURI = uri && *uri && strcmp(uri, "about:blank") ? g_strdup(uri) : homeURL();
    settingsRestart = TRUE;
    memRestart(NULL);
    return G_SOURCE_REMOVE;
}

/* Safer browsing, WebGL and WebGPU (settings.c; README: "Security"). safer-browsing
 * turns the JavaScript JIT and WebAssembly off in every WebProcess that
 * starts (ps5wk-child.cpp configureJIT) and WebGL and WebGPU off here; no-webgl
 * and no-webgpu turn WebGL or WebGPU off alone. WebGL is one WebKitSettings, shared by every tab
 * (private ones too): it applies to pages loaded from then on. */
#define SAFER_BROWSING_FLAG "/data/ps5webkit/safer-browsing"
#define NO_WEBGL_FLAG "/data/ps5webkit/no-webgl"
/* WebGPU (Dawn on RADV, spikes/12-webgpu): on unless this file is there
 * (on by default from 0.2.0; before, a webgpu-on file turned it on), and
 * off with Safer browsing whatever it says. */
#define NO_WEBGPU_FLAG "/data/ps5webkit/no-webgpu"
/* RADV's Vulkan entry point: linked into the title (package.sh), not into a
 * program built without it (the payload-style ps5browser, ps5wk-shot). */
void* vk_icdGetInstanceProcAddr(void* instance, const char* name) __attribute__((weak));
static gboolean saferBrowsing;

static gboolean flagFile(const char* path)
{
    int fd = open(path, O_RDONLY); /* not access(): see settings.c */
    if (fd < 0)
        return FALSE;
    close(fd);
    return TRUE;
}

static void applyWebContentSettings(void)
{
    saferBrowsing = flagFile(SAFER_BROWSING_FLAG);
    gboolean webgl = !saferBrowsing && !flagFile(NO_WEBGL_FLAG);
    WebKitSettings* settings = webView ? webkit_web_view_get_settings(webView) : NULL;
    if (settings && webkit_settings_get_enable_webgl(settings) != webgl) {
        webkit_settings_set_enable_webgl(settings, webgl);
        spike_log("settings: WebGL %s%s", webgl ? "on" : "off", saferBrowsing ? " (Safer browsing)" : "");
    }
    /* WebGPU has no WebKitSettings property: it is the feature "WebGPU"
     * (the WebGPUEnabled preference). Every build has the feature, so in a
     * program without the Vulkan driver it stays off: on, pages would find a
     * navigator.gpu with nothing behind it and not fall back to WebGL. */
    gboolean webgpu = !saferBrowsing && !flagFile(NO_WEBGPU_FLAG) && vk_icdGetInstanceProcAddr;
    WebKitFeatureList* features = settings ? webkit_settings_get_all_features() : NULL;
    WebKitFeature* feature = features ? webkit_feature_list_find(features, "WebGPU") : NULL;
    if (feature && webkit_settings_get_feature_enabled(settings, feature) != webgpu) {
        webkit_settings_set_feature_enabled(settings, feature, webgpu);
        spike_log("settings: WebGPU %s%s", webgpu ? "on" : "off", saferBrowsing ? " (Safer browsing)" : "");
    }
    if (features)
        webkit_feature_list_unref(features);
}

/* From a route thread (Settings): WebKit's settings change on the main loop. */
static gboolean applyWebContentSettingsOnMain(gpointer data)
{
    (void)data;
    applyWebContentSettings();
    return G_SOURCE_REMOVE;
}

gboolean ps5wk_safer_browsing(void)
{
    return saferBrowsing;
}

/* The browser menu's shield button: Safer browsing on or off, and the page
 * shown again in a new WebProcess, which reads it (the JIT). */
void ps5wk_safer_browsing_toggle(void)
{
    gboolean on = !flagFile(SAFER_BROWSING_FLAG);
    char* message = NULL;
    int changed = 0;
    gboolean ok = ps5wk_settings_update(on ? "safer=1" : "safer=0", FALSE, &message, &changed);
    spike_log("settings: Safer browsing %s from the menu: %s", on ? "on" : "off", message ? message : "");
    g_free(message);
    if (!ok) {
        wpe_display_ps5_show_message(WPE_DISPLAY_PS5(display), "Couldn't change Safer browsing", 3);
        return;
    }
    applyWebContentSettings();
    /* Safer browsing also decides where pages run (main): with pages in the
     * browser process (or about to be), the browser restarts. */
    const gboolean browserRestart = inTitleWeb || !flagFile("/data/ps5webkit/no-pages-in-browser");
    const char* error = browserRestart ? restartBrowser("Safer browsing (the menu)") : NULL;
    if (error)
        spike_log("settings: Safer browsing: no browser restart: %s", error);
    wpe_display_ps5_show_message(WPE_DISPLAY_PS5(display), error
        ? "Safer browsing changes when the browser restarts"
        : on ? (browserRestart ? "Safer browsing: no JavaScript JIT, WebAssembly, WebGL or WebGPU. Restarting the browser…"
                               : "Safer browsing: no JavaScript JIT, WebAssembly, WebGL or WebGPU. Pages run slower.")
             : (browserRestart ? "Safer browsing off: restarting the browser…" : "Safer browsing off: the JIT, WebAssembly and WebGL are back"), 4);
    if (!browserRestart)
        g_idle_add(restartPageOnMain, NULL);
}

static void dataCleared(GObject* manager, GAsyncResult* result, gpointer data)
{
    const char* what = data;
    GError* error = NULL;
    ps5wk_profile_storage_changed();
    if (webkit_website_data_manager_clear_finish(WEBKIT_WEBSITE_DATA_MANAGER(manager), result, &error)) {
        spike_log("settings: %s cleared", what);
        ps5wk_settings_set_status("%s cleared.", what);
    } else {
        spike_log("settings: %s not cleared: %s", what, error ? error->message : "?");
        ps5wk_settings_set_status("%s not cleared: %s", what, error ? error->message : "unknown error");
        g_clear_error(&error);
    }
}

static gboolean clearDownloadsOnMain(gpointer data)
{
    (void)data;
    ps5wk_downloads_clear_finished();
    ps5wk_profile_storage_changed();
    ps5wk_settings_set_status("Finished downloads cleared.");
    return G_SOURCE_REMOVE;
}

enum { CLEAR_COOKIES, CLEAR_ALL, CLEAR_CACHE };

static gboolean clearDataOnMain(gpointer data)
{
    int what = GPOINTER_TO_INT(data);
    if (!networkSession || windDownStart)
        return G_SOURCE_REMOVE;
    static const WebKitWebsiteDataTypes types[] = { WEBKIT_WEBSITE_DATA_COOKIES, WEBKIT_WEBSITE_DATA_ALL,
        /* the cache: the HTTP caches and what sites' service workers keep
         * (CacheStorage, under the same folder Settings counts as the cache) */
        WEBKIT_WEBSITE_DATA_DISK_CACHE | WEBKIT_WEBSITE_DATA_MEMORY_CACHE | WEBKIT_WEBSITE_DATA_DOM_CACHE };
    static const char* const names[] = { "Cookies", "All website data", "The webpage cache" };
    /* Timespan 0: everything, however old. */
    webkit_website_data_manager_clear(webkit_network_session_get_website_data_manager(networkSession),
        types[what], 0, NULL, dataCleared, (gpointer)names[what]);
    return G_SOURCE_REMOVE;
}

/* One command to the launcher payload; its reply line in reply. */
static gboolean launcherAsk(const char* command, char* reply, size_t size)
{
    reply[0] = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return FALSE;
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons(PS5WK_LAUNCHER_PORT);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval timeout = { .tv_sec = 3 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    ssize_t n = -1;
    if (!connect(fd, (struct sockaddr*)&address, sizeof address) && send(fd, command, strlen(command), 0) == (ssize_t)strlen(command))
        n = recv(fd, reply, size - 1, 0);
    close(fd);
    reply[n > 0 ? n : 0] = 0;
    reply[strcspn(reply, "\r\n")] = 0;
    return n > 0;
}

/* "Restart browser": the launcher payload (tools/launcher) starts titles.
 * It must be there and see this title running; then the page to come back
 * to goes in PS5WK_PENDING_URL, the title winds down as for "quit", and
 * title_exit.c sends the launcher "kill -9" and "launch PPSA99207" on one
 * connection (it reads the second line once the kill is done). NULL, or
 * why not. Never on another title: the launcher kills the running app,
 * which is this one. */
/* The restart helper (apps/relaunch/ps5wk-relaunch.c), sent to elfldr by
 * restartBrowser: 0 none; 1 sent, not ready yet; 2 ready, the wind-down
 * runs and spike_title_exit_helper tells it to go. */
#define PS5WK_RELAUNCH_ELF "/app0/ps5wk-relaunch.elf"
static gint relaunchState;
static char relaunchGoFile[96];
/* The helper was sent to close the browser, not to start it again
 * (ps5wk_close_browser). Main thread. */
static gboolean relaunchClosing;

static gboolean relaunchFailedOnMain(gpointer data)
{
    (void)data;
    if (relaunchClosing) {
        relaunchClosing = FALSE;
        wpe_display_ps5_show_progress(WPE_DISPLAY_PS5(display), NULL, 0, 0);
        wpe_display_ps5_show_message(WPE_DISPLAY_PS5(display), "Parallax Browser couldn't close itself: close it from the home screen", 5);
        return G_SOURCE_REMOVE;
    }
    unlink(PS5WK_PENDING_URL);
    ps5wk_updates_restart_failed();
    ps5wk_settings_set_status("The browser couldn't restart itself. Close it and start it again from the home screen.");
    wpe_display_ps5_show_message(WPE_DISPLAY_PS5(display), "The browser couldn't restart itself: close it and start it again", 5);
    return G_SOURCE_REMOVE;
}

/* The helper's lines (a thread of the process manager's). */
static void relaunchOutput(const char* line, gpointer data)
{
    (void)data;
    if (strstr(line, "[relaunch] ready") && g_atomic_int_compare_and_exchange(&relaunchState, 1, 2)) {
        spike_log("settings: the restart helper is ready; the browser winds down");
        g_main_context_invoke(NULL, beginWindDown, NULL);
    }
}

static void relaunchEnded(gboolean launched, gpointer data)
{
    (void)data;
    if (g_atomic_int_compare_and_exchange(&relaunchState, 1, 0)) {
        spike_log("settings: the restart helper %s before it was ready: no restart", launched ? "ended" : "never started");
        g_idle_add(relaunchFailedOnMain, NULL);
    }
}

/* title_exit.c, once main has returned (the wind-down is done): the helper
 * SIGKILLs the title and starts it again. 0: it was told to. */
int spike_title_exit_helper(void);
int spike_title_exit_helper(void)
{
    if (g_atomic_int_get(&relaunchState) != 2)
        return -1;
    int fd = open(relaunchGoFile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        spike_log("restart helper: can't create %s (errno %d)", relaunchGoFile, errno);
        return -1;
    }
    close(fd);
    spike_log("closing the title through the restart helper (SIGKILL%s)", relaunchClosing ? "" : ", then it starts the title again");
    return 0;
}

static const char* restartBrowserWith(const char* from, const char* staging);

static const char* restartBrowser(const char* from)
{
    return restartBrowserWith(from, NULL);
}

/* An update (updates.c): the helper installs the release in staging once
 * the title is gone. Only through the helper: the launcher payload can't
 * install. */
const char* ps5wk_restart_for_update(const char* staging, const char* from)
{
    if (!staging || strlen(staging) > 120 || strchr(staging, ':') || strchr(staging, ' '))
        return "the update's folder can't be passed to the restart helper";
    if (!fileExists(PS5WK_RELAUNCH_ELF) || !wpe_process_manager_get_default())
        return "the restart helper is missing";
    return restartBrowserWith(from, staging);
}

static const char* restartBrowserWith(const char* from, const char* staging)
{
    if (!spike_title_relaunch)
        return "only the PS5 title can restart itself";
    const char* title = staging ? PS5WK_TITLE_ID : ownTitleId();
    if (windDownStart || g_atomic_int_get(&relaunchState))
        return "the browser is already closing";
    /* The helper, or else the launcher payload (tools/launcher, developers). */
    const gboolean helper = fileExists(PS5WK_RELAUNCH_ELF) && wpe_process_manager_get_default();
    char reply[160] = "";
    if (!helper && staging)
        return "the restart helper is missing";
    if (!helper) {
        if (!launcherAsk("status\n", reply, sizeof reply))
            return "the restart helper is missing and the launcher payload isn't running: close the browser and start it again from the home screen";
        if (strncmp(reply, "OK ", 3) || !strstr(reply, title)) {
            spike_log("settings: restart refused, launcher status \"%s\"", reply);
            return "the launcher doesn't see the browser running";
        }
    }
    g_mutex_lock(&shownLock);
    const char* back = shownURI && !isSettingsURI(shownURI) && !g_str_has_prefix(shownURI, PS5WK_GAMEPAD_URL) ? shownURI : settingsReturnURI;
    const char* error = NULL;
    /* Not a private page: open-url.txt outlives the restart, which comes
     * back in normal browsing. An update comes back to the saved tabs as
     * they are. */
    char* uri = !staging && back && *back && !ps5wk_browser_private() ? pushNormalize(back, &error) : NULL;
    g_mutex_unlock(&shownLock);
    if (uri) {
        int fd = open(PS5WK_PENDING_URL, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            (void)!write(fd, uri, strlen(uri));
            close(fd);
        }
    }
    if (helper) {
        snprintf(relaunchGoFile, sizeof relaunchGoFile, "/data/ps5webkit/home/tmp/relaunch-go-%d", (int)getpid());
        char argument[300];
        if (staging)
            snprintf(argument, sizeof argument, "%s:%d:%s:%s", title, (int)getpid(), relaunchGoFile, staging);
        else
            snprintf(argument, sizeof argument, "%s:%d:%s", title, (int)getpid(), relaunchGoFile);
        g_atomic_int_set(&relaunchState, 1);
        if (!wpe_process_manager_ps5_run_task_elf(wpe_process_manager_get_default(), PS5WK_RELAUNCH_ELF, staging ? "update" : "relaunch", argument,
                relaunchOutput, relaunchEnded, NULL)) {
            g_atomic_int_set(&relaunchState, 0);
            unlink(PS5WK_PENDING_URL);
            g_free(uri);
            return "the restart helper couldn't be started";
        }
        spike_log("settings: browser restart asked by %s, through the restart helper; coming back to %s", from, uri ? uri : "the home page");
        g_free(uri);
        return NULL; /* the wind-down starts when the helper is ready */
    }
    spike_log("settings: browser restart asked by %s; launcher says \"%s\"; coming back to %s", from, reply, uri ? uri : "the home page");
    g_free(uri);
    snprintf(spike_title_relaunch, sizeof spike_title_relaunch, "%s", title);
    g_main_context_invoke(NULL, beginWindDown, NULL);
    return NULL;
}

/* O held (browserui.c): the browser closes itself, as Restart browser does
 * with nothing started after. The restart helper (its type "close")
 * SIGKILLs the title once it has wound down: tabs saved, media stopped,
 * downloads paused. A title that just ends itself gets the system's error
 * screen (title_exit.c), so without the helper it is the launcher payload's
 * SIGKILL (developers), and with neither the browser stays open. NULL (also
 * when it is closing already), or why not. Main thread. */
const char* ps5wk_close_browser(const char* from)
{
    if (!spike_title_relaunch)
        return "only the PS5 title can close itself";
    if (windDownStart || g_atomic_int_get(&relaunchState))
        return NULL;
    if (fileExists(PS5WK_RELAUNCH_ELF) && wpe_process_manager_get_default()) {
        snprintf(relaunchGoFile, sizeof relaunchGoFile, "/data/ps5webkit/home/tmp/relaunch-go-%d", (int)getpid());
        char argument[300];
        snprintf(argument, sizeof argument, "%s:%d:%s", ownTitleId(), (int)getpid(), relaunchGoFile);
        relaunchClosing = TRUE;
        g_atomic_int_set(&relaunchState, 1);
        if (!wpe_process_manager_ps5_run_task_elf(wpe_process_manager_get_default(), PS5WK_RELAUNCH_ELF, "close", argument, relaunchOutput,
                relaunchEnded, NULL)) {
            g_atomic_int_set(&relaunchState, 0);
            relaunchClosing = FALSE;
            return "the helper that closes it couldn't be started";
        }
        spike_log("browser: close asked by %s, through the restart helper", from);
        return NULL; /* the wind-down starts when the helper is ready */
    }
    char reply[160] = "";
    if (!launcherAsk("status\n", reply, sizeof reply))
        return "the restart helper is missing and the launcher payload isn't running";
    spike_log("browser: close asked by %s; the launcher's SIGKILL once main has returned (it says \"%s\")", from, reply);
    g_main_context_invoke(NULL, beginWindDown, NULL);
    return NULL;
}

static void settingsReplyJSON(PushOut* client, int status, gboolean ok, const char* message)
{
    char* quoted = jsonString(message);
    char* reply = g_strdup_printf("{\"ok\":%s,\"%s\":%s}\n", ok ? "true" : "false", ok ? "message" : "error", quoted);
    pushReply(client, status, "application/json", reply);
    g_free(reply);
    g_free(quoted);
}

/* Another device asking while private browsing is shown: not which page
 * (the PS5's own pages are trusted: Settings goes back to it). */
static gboolean hideShownFrom(gboolean trusted)
{
    return !trusted && ps5wk_browser_private();
}

void ps5wk_settings_forget_return(void)
{
    g_mutex_lock(&shownLock);
    g_clear_pointer(&settingsReturnURI, g_free);
    g_mutex_unlock(&shownLock);
}

static char* settingsState(const char* message, gboolean trusted)
{
    gboolean hide = hideShownFrom(trusted);
    char* shown = hide ? g_strdup("") : copyShownURI();
    g_mutex_lock(&shownLock);
    char* back = g_strdup(settingsReturnURI && !hide ? settingsReturnURI : "");
    g_mutex_unlock(&shownLock);
    char* shownJSON = jsonString(shown);
    char* backJSON = jsonString(back);
    char* messageJSON = message ? jsonString(message) : NULL;
    /* The ad blocker's site buttons are for the page Settings was opened
     * from (R3), or the page shown (another device). */
    char* adblock = ps5wk_adblock_json(isSettingsURI(shown) ? back : shown);
    /* The same page for the pop-ups row. Another device during private
     * browsing (no page told): the list as saved, not that session's. */
    char* popups = ps5wk_popups_json(isSettingsURI(shown) ? back : shown, hide);
    /* For the "Send from your phone" card (on the PS5 only). */
    char* link = linkJSON();
    char* downloads = ps5wk_downloads_summary_json();
    char* storage = ps5wk_profile_storage_json();
    char* update = ps5wk_updates_json();
    char* extra = g_strdup_printf("\"started\":%lld,\"uri\":%s,\"returnUri\":%s,\"pin\":%s,\"localOnly\":%s,\"link\":%s,\"downloads\":%s,"
        "\"storage\":%s,\"update\":%s,%s%s%s%s%s",
        (long long)startedAt, shownJSON, backJSON, pushPIN ? "true" : "false", pushLocalOnly ? "true" : "false", link, downloads, storage, update,
        message ? "\"message\":" : "", message ? messageJSON : "", message ? "," : "", adblock, popups);
    g_free(popups);
    g_free(update);
    g_free(storage);
    g_free(downloads);
    g_free(link);
    g_free(adblock);
    char* state = ps5wk_settings_json(extra);
    g_free(extra);
    g_free(messageJSON);
    g_free(backJSON);
    g_free(shownJSON);
    g_free(back);
    g_free(shown);
    return state;
}

#ifdef PS5WK_DEBUG_BUILD
static gboolean crashTitleIn(unsigned seconds, const char* why); /* the crash test, below */
#endif

/* A route thread (the link server's, or a parallax:// request's): the routes
 * above. Replies at once: what needs the main loop is queued there, and its
 * result shows in /settings.json ("status"). trusted: the PS5's own page
 * (parallax://settings), which needs no PIN. */
static void settingsServe(PushOut* client, const char* from, gboolean trusted, gboolean get, gboolean post, const char* path,
    const char* query, const char* body, const char* type, gboolean pinOK)
{
    if (!strcmp(path, "/settings") && get) {
        pushReply(client, 200, "text/html; charset=utf-8", ps5wk_settings_page);
        return;
    }
    if (!strcmp(path, "/gamepad") && get) { /* its script uses /browser/gamepad */
        pushReply(client, 200, "text/html; charset=utf-8", ps5wk_gamepad_page_html);
        return;
    }
    if (!strcmp(path, "/update") && get) { /* its script uses /update.json and POST /update */
        pushReply(client, 200, "text/html; charset=utf-8", ps5wk_update_page_html);
        return;
    }
    gboolean known = ((!strcmp(path, "/settings.json") || !strcmp(path, "/update.json")) && get)
        || (post && (!strcmp(path, "/settings") || !strcmp(path, "/restart") || !strcmp(path, "/clear") || !strcmp(path, "/adblock")
            || !strcmp(path, "/popups") || !strcmp(path, "/update")));
    if (!known) {
        settingsReplyJSON(client, !strcmp(path, "/settings.json") || !strcmp(path, "/restart") || !strcmp(path, "/clear")
            || !strcmp(path, "/settings") || !strcmp(path, "/adblock") || !strcmp(path, "/popups") || !strcmp(path, "/update") || !strcmp(path, "/update.json") ? 405 : 404,
            FALSE, "method not allowed or no such page");
        return;
    }
    if (!pinOK && !trusted) {
        settingsReplyJSON(client, 403, FALSE, "wrong or missing PIN");
        return;
    }
    if (windDownStart && post) {
        settingsReplyJSON(client, 503, FALSE, "the browser is closing");
        return;
    }
    if (!strcmp(path, "/settings.json")) {
        char* state = settingsState(NULL, trusted);
        pushReply(client, 200, "application/json", state);
        g_free(state);
    } else if (!strcmp(path, "/update.json")) {
        char* state = ps5wk_updates_json();
        pushReply(client, 200, "application/json", state);
        g_free(state);
    } else if (!strcmp(path, "/update")) {
        char* action = query ? formValue(query, "do") : NULL;
        if (!action)
            action = formValue(body, "do");
        const char* error = ps5wk_updates_action(action, from);
        spike_log("settings: update %s from %s: %s", action ? action : "?", from, error ? error : "ok");
        settingsReplyJSON(client, error ? 409 : 200, !error, error ? error : "ok");
        g_free(action);
    } else if (!strcmp(path, "/settings")) {
        gboolean json = strstr(type, "json") || *body == '{';
        char* message = NULL;
        int changed = 0;
        gboolean ok = ps5wk_settings_update(body, json, &message, &changed);
        spike_log("settings from %s: %s (%.300s)", from, message, strstr(body, "link_pin") ? "the PIN setting" : body);
        ps5wk_push_reload_pin(); /* applies at once */
        ps5wk_adblock_setting_changed(); /* applies at once (no restart) */
        applyPerfOverlaySetting();
        g_idle_add(applyWebContentSettingsOnMain, NULL); /* WebGL at once; the JIT with the next WebProcess */
        /* Safer browsing on with pages in the browser process: they would
         * keep running here, with the JIT and WebAssembly, until a restart.
         * Restart now, as the menu's shield does. */
        if (inTitleWeb && flagFile(SAFER_BROWSING_FLAG)) {
            const char* error = restartBrowser(from);
            spike_log("settings: Safer browsing on with pages in the browser process: %s", error ? error : "restarting the browser");
            if (!error)
                ps5wk_settings_set_status("Safer browsing: restarting the browser…");
        }
        if (ok || changed) {
            char* state = settingsState(message, trusted);
            pushReply(client, ok ? 200 : 503, "application/json", state);
            g_free(state);
        } else
            settingsReplyJSON(client, 400, FALSE, message);
        g_free(message);
    } else if (!strcmp(path, "/adblock")) {
        char* action = query ? formValue(query, "do") : NULL;
        if (!action)
            action = formValue(body, "do");
        char* site = query ? formValue(query, "site") : NULL;
        if (!site)
            site = formValue(body, "site");
        const char* error = NULL;
        char* done = NULL;
        if (action && !strcmp(action, "update")) {
            error = ps5wk_adblock_update(from);
            done = g_strdup("Checking for a new list.");
        } else if (action && (!strcmp(action, "allow") || !strcmp(action, "block"))) {
            gboolean allow = !strcmp(action, "allow");
            error = site ? ps5wk_adblock_set_allowed(site, allow, TRUE) : "site=<host> missing";
            done = g_strdup_printf(allow ? "Ads allowed on %s." : "Ads blocked on %s again.", site ? site : "");
        } else
            error = "do=update, do=allow&site=<host> or do=block&site=<host>";
        spike_log("settings: adblock %s%s%s from %s: %s", action ? action : "?", site ? " " : "", site ? site : "", from, error ? error : "ok");
        if (error)
            settingsReplyJSON(client, 400, FALSE, error);
        else {
            char* state = settingsState(done, trusted);
            pushReply(client, 200, "application/json", state);
            g_free(state);
        }
        g_free(done);
        g_free(action);
        g_free(site);
    } else if (!strcmp(path, "/popups")) {
        char* action = query ? formValue(query, "do") : NULL;
        if (!action)
            action = formValue(body, "do");
        char* site = query ? formValue(query, "site") : NULL;
        if (!site)
            site = formValue(body, "site");
        const char* error = NULL;
        char* done = NULL;
        if (action && (!strcmp(action, "allow") || !strcmp(action, "block"))) {
            gboolean allow = !strcmp(action, "allow");
            error = site ? ps5wk_popups_set_allowed(site, allow) : "site=<host> missing";
            done = g_strdup_printf(allow ? "Pop-ups allowed on %s. Try again on the page." : "Pop-ups blocked on %s again.", site ? site : "");
        } else
            error = "do=allow&site=<host> or do=block&site=<host>";
        spike_log("settings: popups %s%s%s from %s: %s", action ? action : "?", site ? " " : "", site ? site : "", from, error ? error : "ok");
        if (error)
            settingsReplyJSON(client, 400, FALSE, error);
        else {
            char* state = settingsState(done, trusted);
            pushReply(client, 200, "application/json", state);
            g_free(state);
        }
        g_free(done);
        g_free(action);
        g_free(site);
    } else {
        char* scope = query ? formValue(query, !strcmp(path, "/restart") ? "scope" : "what") : NULL;
        if (!scope)
            scope = formValue(body, !strcmp(path, "/restart") ? "scope" : "what");
        if (!strcmp(path, "/restart") && scope && (!strcmp(scope, "page") || !strcmp(scope, "web")) && inTitleWeb) {
            /* Pages in the browser process: a page restart is a browser restart (restartPageOnMain). */
            const char* error = restartBrowser(from);
            if (!error)
                ps5wk_settings_set_status("Restarting the browser…");
            settingsReplyJSON(client, error ? 503 : 200, !error, error ? error : "Restarting the browser (pages run in the browser process).");
        } else if (!strcmp(path, "/restart") && scope && (!strcmp(scope, "page") || !strcmp(scope, "web"))) {
            spike_log("settings: page restart asked by %s", from);
            ps5wk_settings_set_status("Restarting the page…");
            g_idle_add(restartPageOnMain, NULL);
            settingsReplyJSON(client, 200, TRUE, "Restarting the page.");
        } else if (!strcmp(path, "/restart") && scope && !strcmp(scope, "crash") && inTitleWeb) {
            /* Pages in the browser process: no WebProcess of their own to
             * kill. A development build crashes the title itself (the crash
             * report, the end, "the last run crashed" at the next start). */
#ifdef PS5WK_DEBUG_BUILD
            gboolean crashing = crashTitleIn(1, "POST /restart?scope=crash, pages in the browser process");
            spike_log("settings: crash test asked by %s: %s", from, crashing ? "the title crashes in 1 s" : "no thread to crash it");
            settingsReplyJSON(client, crashing ? 200 : 503, crashing,
                crashing ? "Pages run in the browser process: the browser itself crashes in 1 s." : "Couldn't start the crash test.");
#else
            spike_log("settings: crash test asked by %s: pages run in the browser process, nothing to kill", from);
            settingsReplyJSON(client, 409, FALSE,
                "Pages run in the browser process, so there is no separate WebProcess to kill. Turn off \"Pages in the browser process\" to test a page crash.");
#endif
        } else if (!strcmp(path, "/restart") && scope && !strcmp(scope, "crash")) {
            /* Crash-recovery tests (COMPOSITING-PLAN.md, M6): the WebProcess
             * pid from its memory status file (written every 5 s). */
            int webPid = 0;
            double committed = 0, limit = 0;
            ps5wk_webmem_over(&webPid, &committed, &limit);
            if (webPid <= 0) {
                spike_log("settings: crash test asked by %s: no WebProcess pid known yet (its status file comes every 5 s)", from);
                settingsReplyJSON(client, 503, FALSE, "No WebProcess to kill yet: try again in a few seconds.");
            } else {
                int rc = kill(webPid, SIGKILL);
                spike_log("settings: crash test asked by %s: kill(%d, SIGKILL) = %d (errno %d)", from, webPid, rc, rc ? errno : 0);
                settingsReplyJSON(client, rc ? 503 : 200, !rc, rc ? "The WebProcess couldn't be killed." : "WebProcess killed.");
            }
        } else if (!strcmp(path, "/restart") && scope && !strcmp(scope, "browser")) {
            const char* error = restartBrowser(from);
            if (!error)
                ps5wk_settings_set_status("Restarting the browser…");
            settingsReplyJSON(client, error ? 503 : 200, !error, error ? error : "Restarting the browser.");
        } else if (!strcmp(path, "/clear") && scope && (!strcmp(scope, "cookies") || !strcmp(scope, "all") || !strcmp(scope, "cache"))) {
            int what = !strcmp(scope, "all") ? CLEAR_ALL : !strcmp(scope, "cache") ? CLEAR_CACHE : CLEAR_COOKIES;
            static const char* const names[] = { "cookies", "all website data", "the webpage cache" };
            spike_log("settings: clearing %s, asked by %s", names[what], from);
            g_idle_add(clearDataOnMain, GINT_TO_POINTER(what));
            settingsReplyJSON(client, 200, TRUE, what == CLEAR_ALL ? "Clearing all website data." : what == CLEAR_CACHE ? "Clearing the webpage cache." : "Clearing cookies.");
        } else if (!strcmp(path, "/clear") && scope && !strcmp(scope, "downloads")) {
            spike_log("settings: clearing finished downloads, asked by %s", from);
            g_idle_add(clearDownloadsOnMain, NULL);
            settingsReplyJSON(client, 200, TRUE, "Deleting the finished downloads.");
        } else
            settingsReplyJSON(client, 400, FALSE, !strcmp(path, "/restart") ? "scope=page or scope=browser" : "what=cookies, what=cache, what=all or what=downloads");
        g_free(scope);
    }
}

/* ---- Finished downloads to another device (GET /downloads/<name>) ----
 * A thread per transfer (at most 4), so a 2 GB file to a phone doesn't stop
 * the link server (Settings, /open) for minutes. Range: bytes=a-b, a- and
 * -n (one range); 416 outside the file. */
#define PS5WK_FILE_SENDERS 4
static gint fileSenders;

typedef struct {
    int client;
    int fd;
    gint64 size, start, length;
    gboolean partial, head;
    char* name;
    char* from;
} FileSend;

static void* fileSendThread(void* data)
{
    FileSend* job = data;
    struct timeval timeout = { .tv_sec = 30 };
    setsockopt(job->client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    char* escaped = g_uri_escape_string(job->name, NULL, FALSE);
    char* range = job->partial ? g_strdup_printf("Content-Range: bytes %" G_GINT64_FORMAT "-%" G_GINT64_FORMAT "/%" G_GINT64_FORMAT "\r\n", job->start,
        job->start + job->length - 1, job->size) : g_strdup("");
    char* head = g_strdup_printf("HTTP/1.1 %s\r\nContent-Type: application/octet-stream\r\nContent-Length: %" G_GINT64_FORMAT "\r\n%s"
        "Accept-Ranges: bytes\r\nContent-Disposition: attachment; filename*=UTF-8''%s\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
        job->partial ? "206 Partial Content" : "200 OK", job->length, range, escaped);
    g_free(range);
    gboolean ok = send(job->client, head, strlen(head), 0) == (ssize_t)strlen(head);
    gint64 sent = 0, startTime = g_get_monotonic_time();
    if (ok && !job->head && lseek(job->fd, job->start, SEEK_SET) == job->start) {
        const size_t size = 256 * 1024;
        char* buffer = g_malloc(size);
        while (sent < job->length) {
            ssize_t n = read(job->fd, buffer, (size_t)MIN((gint64)size, job->length - sent));
            if (n <= 0)
                break;
            ssize_t done = 0;
            while (done < n) {
                ssize_t w = send(job->client, buffer + done, (size_t)(n - done), 0);
                if (w <= 0)
                    break;
                done += w;
            }
            if (done < n)
                break;
            sent += n;
        }
        g_free(buffer);
    }
    double seconds = (g_get_monotonic_time() - startTime) / 1e6;
    spike_log("push: %s to %s: %" G_GINT64_FORMAT " of %" G_GINT64_FORMAT " bytes%s in %.1f s (%.1f MB/s)", job->name, job->from, sent, job->head ? 0 : job->length,
        job->partial ? " (a range)" : "", seconds, seconds > 0 ? sent / 1048576.0 / seconds : 0);
    g_free(head);
    g_free(escaped);
    close(job->fd);
    close(job->client);
    g_free(job->name);
    g_free(job->from);
    g_free(job);
    g_atomic_int_add(&fileSenders, -1);
    return NULL;
}

/* "bytes=a-b", "bytes=a-", "bytes=-n": the range in a file of size bytes;
 * FALSE when it can't be served (416). */
static gboolean parseByteRange(const char* value, gint64 size, gint64* start, gint64* length)
{
    if (g_ascii_strncasecmp(value, "bytes=", 6) || strchr(value, ','))
        return FALSE;
    const char* p = value + 6;
    char* end = NULL;
    if (*p == '-') {
        gint64 n = g_ascii_strtoll(p + 1, &end, 10);
        if (end == p + 1 || n <= 0)
            return FALSE;
        *start = n >= size ? 0 : size - n;
    } else {
        *start = g_ascii_strtoll(p, &end, 10);
        if (end == p || *end != '-' || *start >= size)
            return FALSE;
        p = end + 1;
        if (*p) {
            gint64 last = g_ascii_strtoll(p, &end, 10);
            if (end == p || last < *start)
                return FALSE;
            *length = MIN(last, size - 1) - *start + 1;
            return TRUE;
        }
    }
    *length = size - *start;
    return *length > 0;
}

/* TRUE: the client socket was handed to a sending thread. */
static gboolean serveDownloadFile(PushOut* client, const char* from, const char* encodedName, const char* rangeHeader, gboolean head)
{
    char* name = g_uri_unescape_string(encodedName, NULL);
    char* path = name ? ps5wk_downloads_finished_path(name) : NULL;
    int fd = path ? open(path, O_RDONLY | O_NOFOLLOW) : -1;
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        spike_log("push: %s asked for /downloads/%s: no such finished download", from, encodedName);
        pushReply(client, 404, "text/plain", "ERR no such finished download\n");
        if (fd >= 0)
            close(fd);
        g_free(name);
        g_free(path);
        return FALSE;
    }
    FileSend* job = g_new0(FileSend, 1);
    job->client = client->fd;
    job->fd = fd;
    job->size = st.st_size;
    job->start = 0;
    job->length = st.st_size;
    job->head = head;
    job->name = name;
    job->from = g_strdup(from);
    g_free(path);
    if (rangeHeader && *rangeHeader) {
        if (!parseByteRange(rangeHeader, job->size, &job->start, &job->length)) {
            char* reply = g_strdup_printf("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%" G_GINT64_FORMAT "\r\n"
                "Content-Length: 0\r\nConnection: close\r\n\r\n", job->size);
            send(client->fd, reply, strlen(reply), 0);
            g_free(reply);
            close(fd);
            g_free(job->name);
            g_free(job->from);
            g_free(job);
            return FALSE;
        }
        job->partial = TRUE;
    }
    if (g_atomic_int_add(&fileSenders, 1) >= PS5WK_FILE_SENDERS) {
        g_atomic_int_add(&fileSenders, -1);
        pushReply(client, 503, "text/plain", "ERR too many downloads at once; try again\n");
        close(fd);
        g_free(job->name);
        g_free(job->from);
        g_free(job);
        return FALSE;
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, fileSendThread, job)) {
        g_atomic_int_add(&fileSenders, -1);
        pushReply(client, 503, "text/plain", "ERR no thread\n");
        close(fd);
        g_free(job->name);
        g_free(job->from);
        g_free(job);
        return FALSE;
    }
    pthread_detach(thread);
    return TRUE;
}

#ifdef PS5WK_DEBUG_BUILD
/* The disk write test (apps/common/writetest.c, which lists what a test can
 * vary): development builds only.
 *   POST /debug/write-test   dir= mb= chunk= sync= direct= ... (query or form)
 *        proc=title (default): in this process, on thread=new (default, a
 *        thread of its own) or thread=main (the main loop, which stops for
 *        the whole test); proc=payload: in a ps5wk-child task payload.
 *        probe=1: while the test runs, the main loop also does one small
 *        write a second as the browser's own saves do (4 KB, fsync, rename)
 *        and logs how long each took.
 *   GET /debug/write-test    {"running":…,"lines":[…]}: the last test's lines
 * The lines are in the log too ("[writetest] ..."). One test at a time. */
static GMutex writeTestLock;
static GString* writeTestLines;
static gboolean writeTestRunning;
static char* writeTestSpec;
static guint writeTestProbeTimer;
static unsigned writeTestProbes, writeTestProbesSlow;
static double writeTestProbeLongest, writeTestProbeTotal;

static void writeTestKeep(const char* line)
{
    g_mutex_lock(&writeTestLock);
    if (writeTestLines && writeTestLines->len < 256 * 1024) {
        g_string_append(writeTestLines, line);
        g_string_append_c(writeTestLines, '\n');
    }
    g_mutex_unlock(&writeTestLock);
}

static void writeTestSay(const char* line, void* data)
{
    (void)data;
    spike_log("%s", line);
    writeTestKeep(line);
}

static gboolean writeTestProbe(gpointer data)
{
    (void)data;
    double seconds = ps5wk_write_test_probe(writeTestSpec);
    writeTestProbes++;
    if (seconds < 0 || seconds >= 0.05) {
        char line[160];
        writeTestProbesSlow++;
        snprintf(line, sizeof line, "[writetest] main loop probe %u: a 4 KB write, fsync and rename %s%.3f s", writeTestProbes,
            seconds < 0 ? "FAILED after " : "took ", seconds < 0 ? 0.0 : seconds);
        writeTestSay(line, NULL);
    }
    if (seconds > 0) {
        writeTestProbeTotal += seconds;
        writeTestProbeLongest = MAX(writeTestProbeLongest, seconds);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean writeTestEndOnMain(gpointer data)
{
    (void)data;
    if (writeTestProbeTimer) {
        g_source_remove(writeTestProbeTimer);
        writeTestProbeTimer = 0;
        char line[200];
        snprintf(line, sizeof line, "[writetest] main loop probes: %u, %u of 50 ms or more, longest %.3f s, average %.3f s", writeTestProbes,
            writeTestProbesSlow, writeTestProbeLongest, writeTestProbes ? writeTestProbeTotal / writeTestProbes : 0.0);
        writeTestSay(line, NULL);
    }
    g_mutex_lock(&writeTestLock);
    writeTestRunning = FALSE;
    g_mutex_unlock(&writeTestLock);
    return G_SOURCE_REMOVE;
}

static void* writeTestThread(void* data)
{
    (void)data;
    ps5wk_write_test(writeTestSpec, "title thread", writeTestSay, NULL);
    g_idle_add(writeTestEndOnMain, NULL);
    return NULL;
}

static gboolean writeTestOnMain(gpointer data)
{
    (void)data;
    ps5wk_write_test(writeTestSpec, "title main", writeTestSay, NULL);
    return writeTestEndOnMain(NULL);
}

static void writeTestPayloadOutput(const char* line, gpointer data)
{
    (void)data;
    writeTestKeep(line); /* the task's relay logs it */
}

static void writeTestPayloadEnded(gboolean launched, gpointer data)
{
    (void)data;
    if (!launched)
        writeTestSay("[writetest] the payload did not start", NULL);
    g_idle_add(writeTestEndOnMain, NULL);
}

static void writeTestServe(PushOut* client, const char* from, gboolean get, const char* query, const char* body)
{
    if (get) {
        g_mutex_lock(&writeTestLock);
        GString* reply = g_string_new(NULL);
        g_string_append_printf(reply, "{\"ok\":true,\"running\":%s,\"lines\":[", writeTestRunning ? "true" : "false");
        char** lines = g_strsplit(writeTestLines ? writeTestLines->str : "", "\n", -1);
        for (unsigned i = 0, listed = 0; lines[i]; i++) {
            if (!*lines[i])
                continue;
            char* quoted = jsonString(lines[i]);
            g_string_append_printf(reply, "%s%s", listed++ ? "," : "", quoted);
            g_free(quoted);
        }
        g_strfreev(lines);
        g_mutex_unlock(&writeTestLock);
        g_string_append(reply, "]}\n");
        pushReply(client, 200, "application/json", reply->str);
        g_string_free(reply, TRUE);
        return;
    }
    g_mutex_lock(&writeTestLock);
    gboolean busy = writeTestRunning;
    if (!busy) {
        writeTestRunning = TRUE;
        if (!writeTestLines)
            writeTestLines = g_string_new(NULL);
        g_string_truncate(writeTestLines, 0);
    }
    g_mutex_unlock(&writeTestLock);
    if (busy) {
        settingsReplyJSON(client, 409, FALSE, "a write test is running: GET /debug/write-test shows it");
        return;
    }
    /* Only the test's own keys go on (to a payload's launch header and the
     * log): never the PIN. */
    GString* spec = g_string_new(NULL);
    for (const char* const* key = ps5wk_write_test_keys; *key; key++) {
        char* value = query ? formValue(query, *key) : NULL;
        if (!value && body)
            value = formValue(body, *key);
        if (value) {
            char* escaped = g_uri_escape_string(value, "/", FALSE);
            g_string_append_printf(spec, "%s%s=%s", spec->len ? "&" : "", *key, escaped);
            g_free(escaped);
        }
        g_free(value);
    }
    if (!spec->len)
        g_string_append(spec, "mb=3072");
    char* proc = query ? formValue(query, "proc") : NULL;
    if (!proc && body)
        proc = formValue(body, "proc");
    char* probe = query ? formValue(query, "probe") : NULL;
    if (!probe && body)
        probe = formValue(body, "probe");
    char* thread = formValue(spec->str, "thread");
    g_free(writeTestSpec);
    writeTestSpec = g_string_free(spec, FALSE);
    const gboolean payload = proc && !strcmp(proc, "payload");
    const gboolean onMain = !payload && thread && !strcmp(thread, "main");
    spike_log("[writetest] asked by %s: %s in %s", from, writeTestSpec, payload ? "a payload" : onMain ? "the title, on the main loop" : "the title, on a thread of its own");
    writeTestProbes = writeTestProbesSlow = 0;
    writeTestProbeLongest = writeTestProbeTotal = 0;
    if (probe && !strcmp(probe, "1") && !onMain)
        writeTestProbeTimer = g_timeout_add(1000, writeTestProbe, NULL);
    gboolean started = TRUE;
    pthread_t test;
    if (payload)
        started = strlen(writeTestSpec) < 240 && wpe_process_manager_get_default()
            && wpe_process_manager_ps5_run_task(wpe_process_manager_get_default(), "writetest", writeTestSpec, writeTestPayloadOutput, writeTestPayloadEnded, NULL);
    else if (onMain)
        g_idle_add(writeTestOnMain, NULL);
    else if (!pthread_create(&test, NULL, writeTestThread, NULL))
        pthread_detach(test);
    else
        started = FALSE;
    if (!started)
        g_idle_add(writeTestEndOnMain, NULL);
    settingsReplyJSON(client, started ? 200 : 503, started,
        started ? "Write test started: its lines are in the log ([writetest]) and in GET /debug/write-test." : "The write test couldn't start.");
    g_free(thread);
    g_free(probe);
    g_free(proc);
}

/* The network fetch test (apps/common/nettest.c, which lists what a test can
 * vary; spikes/16-network-in-title): development builds only.
 *   POST /debug/net-test   url= mode= count= ... (query or form)
 *        proc=title (default): in this process, on thread=new (default, a
 *        thread and main context of its own) or thread=main (on the main
 *        loop, beside the UI and the pages in the browser process: where a
 *        NetworkProcess in the title would run; the loop is not stopped);
 *        proc=payload: in a ps5wk-child task payload, where the
 *        NetworkProcess runs now.
 *   GET /debug/net-test    {"running":…,"lines":[…]}: the last test's lines
 * The lines are in the log too ("[nettest] ..."). One test at a time. */
static GMutex netTestLock;
static GString* netTestLines;
static gboolean netTestRunning;
static char* netTestSpec;

static void netTestKeep(const char* line)
{
    g_mutex_lock(&netTestLock);
    if (netTestLines && netTestLines->len < 256 * 1024) {
        g_string_append(netTestLines, line);
        g_string_append_c(netTestLines, '\n');
    }
    g_mutex_unlock(&netTestLock);
}

static void netTestSay(const char* line, void* data)
{
    (void)data;
    spike_log("%s", line);
    netTestKeep(line);
}

static void netTestEnd(void)
{
    g_mutex_lock(&netTestLock);
    netTestRunning = FALSE;
    g_mutex_unlock(&netTestLock);
}

static void* netTestThread(void* data)
{
    (void)data;
    ps5wk_net_test(netTestSpec, "title thread", netTestSay, NULL);
    netTestEnd();
    return NULL;
}

static void netTestEndedOnMain(int failed, void* data)
{
    (void)failed;
    (void)data;
    netTestEnd();
}

static gboolean netTestOnMain(gpointer data)
{
    (void)data;
    if (ps5wk_net_test_start(netTestSpec, "title main", netTestSay, NULL, netTestEndedOnMain, NULL))
        netTestEnd();
    return G_SOURCE_REMOVE;
}

static void netTestPayloadOutput(const char* line, gpointer data)
{
    (void)data;
    netTestKeep(line); /* the task's relay logs it */
}

static void netTestPayloadEnded(gboolean launched, gpointer data)
{
    (void)data;
    if (!launched)
        netTestSay("[nettest] the payload did not start", NULL);
    netTestEnd();
}

static void netTestServe(PushOut* client, const char* from, gboolean get, const char* query, const char* body)
{
    if (get) {
        g_mutex_lock(&netTestLock);
        GString* reply = g_string_new(NULL);
        g_string_append_printf(reply, "{\"ok\":true,\"running\":%s,\"lines\":[", netTestRunning ? "true" : "false");
        char** lines = g_strsplit(netTestLines ? netTestLines->str : "", "\n", -1);
        for (unsigned i = 0, listed = 0; lines[i]; i++) {
            if (!*lines[i])
                continue;
            char* quoted = jsonString(lines[i]);
            g_string_append_printf(reply, "%s%s", listed++ ? "," : "", quoted);
            g_free(quoted);
        }
        g_strfreev(lines);
        g_mutex_unlock(&netTestLock);
        g_string_append(reply, "]}\n");
        pushReply(client, 200, "application/json", reply->str);
        g_string_free(reply, TRUE);
        return;
    }
    g_mutex_lock(&netTestLock);
    gboolean busy = netTestRunning;
    if (!busy) {
        netTestRunning = TRUE;
        if (!netTestLines)
            netTestLines = g_string_new(NULL);
        g_string_truncate(netTestLines, 0);
    }
    g_mutex_unlock(&netTestLock);
    if (busy) {
        settingsReplyJSON(client, 409, FALSE, "a network test is running: GET /debug/net-test shows it");
        return;
    }
    /* Only the test's own keys go on (to a payload's launch header and the
     * log): never the PIN. */
    GString* spec = g_string_new(NULL);
    for (const char* const* key = ps5wk_net_test_keys; *key; key++) {
        char* value = query ? formValue(query, *key) : NULL;
        if (!value && body)
            value = formValue(body, *key);
        if (value) {
            char* escaped = g_uri_escape_string(value, "/:", FALSE);
            g_string_append_printf(spec, "%s%s=%s", spec->len ? "&" : "", *key, escaped);
            g_free(escaped);
        }
        g_free(value);
    }
    char* proc = query ? formValue(query, "proc") : NULL;
    if (!proc && body)
        proc = formValue(body, "proc");
    char* thread = formValue(spec->str, "thread");
    g_free(netTestSpec); /* the test before has ended: netTestRunning was FALSE */
    netTestSpec = g_string_free(spec, FALSE);
    const gboolean payload = proc && !strcmp(proc, "payload");
    const gboolean onMain = !payload && thread && !strcmp(thread, "main");
    spike_log("[nettest] asked by %s: %s in %s", from, netTestSpec, payload ? "a payload" : onMain ? "the title, on the main loop" : "the title, on a thread of its own");
    gboolean started = TRUE;
    pthread_t test;
    if (payload)
        /* A launch header's argument: no spaces, and the line has 255 characters for it. */
        started = strlen(netTestSpec) < 240 && !strchr(netTestSpec, ' ') && wpe_process_manager_get_default()
            && wpe_process_manager_ps5_run_task(wpe_process_manager_get_default(), "nettest", netTestSpec, netTestPayloadOutput, netTestPayloadEnded, NULL);
    else if (onMain)
        g_idle_add(netTestOnMain, NULL);
    else if (!pthread_create(&test, NULL, netTestThread, NULL))
        pthread_detach(test);
    else
        started = FALSE;
    if (!started)
        netTestEnd();
    settingsReplyJSON(client, started ? 200 : 503, started,
        started ? "Network test started: its lines are in the log ([nettest]) and in GET /debug/net-test." : "The network test couldn't start (in a payload, the test's description must be under 240 characters).");
    g_free(thread);
    g_free(proc);
}
#endif

/* TRUE: the client socket is someone else's now (a file transfer). */
static gboolean pushRoute(PushOut* client, const char* from, gboolean trusted, const char* method, char* target, const char* headers,
    const char* body);

/* One route at a time (the link server's thread and parallax:// requests'):
 * the routes were written for a single thread. */
static GMutex routeLock;

/* Push thread: one HTTP request on client. TRUE: the socket is someone
 * else's now (a file transfer). */
static gboolean pushServe(int fd, const char* from)
{
    PushOut out = { .fd = fd };
    PushOut* client = &out;
    char* request = g_malloc(PS5WK_PUSH_MAX + 1);
    size_t used = 0, headerEnd = 0, contentLength = 0;
    gint64 deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
    int status = 0;
    for (;;) {
        if (headerEnd && used >= headerEnd + contentLength)
            break;
        if (used >= PS5WK_PUSH_MAX) {
            status = 413;
            break;
        }
        int wait = (int)((deadline - g_get_monotonic_time()) / 1000);
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (wait <= 0 || poll(&p, 1, wait) <= 0) {
            status = 408;
            break;
        }
        ssize_t n = recv(fd, request + used, PS5WK_PUSH_MAX - used, 0);
        if (n <= 0) {
            status = 400;
            break;
        }
        used += (size_t)n;
        request[used] = 0;
        if (!headerEnd) {
            char* end = strstr(request, "\r\n\r\n");
            if (end) {
                headerEnd = (size_t)(end - request) + 4;
                char value[32];
                if (headerValue(request, "Content-Length", value, sizeof value))
                    contentLength = strtoul(value, NULL, 10);
                if (contentLength > PS5WK_PUSH_MAX - headerEnd) {
                    status = 413;
                    break;
                }
            }
        }
    }
    if (status) {
        if (status != 400 || used)
            pushReply(client, status, "text/plain", status == 408 ? "ERR request too slow\n" : status == 413 ? "ERR request too large\n" : "ERR bad request\n");
        g_free(request);
        return FALSE;
    }
    request[headerEnd - 2] = 0; /* headers end with one \r\n */
    const char* body = request + headerEnd;
    request[headerEnd + contentLength] = 0;

    char method[8] = "", target[2048] = "";
    if (sscanf(request, "%7s %2047s", method, target) != 2) {
        pushReply(client, 400, "text/plain", "ERR bad request\n");
        g_free(request);
        return FALSE;
    }
    const char* headers = strchr(request, '\n') ? strchr(request, '\n') + 1 : "";
    g_mutex_lock(&routeLock);
    gboolean handed = pushRoute(client, from, FALSE, method, target, headers, body);
    g_mutex_unlock(&routeLock);
    g_free(request);
    return handed;
}

/* ---- Signing in ----
 * A phone or computer gives the PIN once (the sign-in page, or ?pin= in
 * the address: the QR code) and gets a cookie, parallax_session, that
 * stands for it from then on: an HMAC of the PIN with a key made once on
 * this console, so it outlives a restart, and a new PIN signs every device
 * out. Not for 127.0.0.1: web pages in this browser reach it too. */
#define PS5WK_SESSION_KEY "/data/ps5webkit/push-session-key.txt"

/* pushPIN changed (or at start): its cookie value. */
static void sessionUpdate(void)
{
    char value[sizeof pushSession] = "";
    gchar* key = NULL;
    if (pushPIN && g_file_get_contents(PS5WK_SESSION_KEY, &key, NULL, NULL))
        g_strstrip(key);
    if (pushPIN && (!key || strlen(key) < 32)) {
        g_free(key);
        key = NULL;
        unsigned char bytes[32];
        int fd = open("/dev/urandom", O_RDONLY);
        gboolean ok = fd >= 0 && read(fd, bytes, sizeof bytes) == (ssize_t)sizeof bytes;
        if (fd >= 0)
            close(fd);
        if (ok) {
            GString* hex = g_string_new(NULL);
            for (size_t i = 0; i < sizeof bytes; i++)
                g_string_append_printf(hex, "%02x", bytes[i]);
            key = g_string_free(hex, FALSE);
            if (!g_file_set_contents(PS5WK_SESSION_KEY, key, -1, NULL))
                spike_log("push: can't write %s: signing in lasts until the PIN or the browser changes", PS5WK_SESSION_KEY);
        } else
            spike_log("push: no /dev/urandom: no sign-in cookie (the PIN on each page)");
    }
    if (pushPIN && key) {
        gchar* mac = g_compute_hmac_for_string(G_CHECKSUM_SHA256, (const guchar*)key, strlen(key), pushPIN, -1);
        snprintf(value, sizeof value, "%s", mac);
        g_free(mac);
    }
    g_free(key);
    memcpy(pushSession, value, sizeof value);
}

/* The parallax_session cookie in a Cookie header, into out ("" none). */
static void sessionCookie(const char* cookies, char* out, size_t size)
{
    out[0] = 0;
    for (const char* c = cookies; c && *c; c = strchr(c, ';')) {
        while (*c == ';' || *c == ' ')
            c++;
        if (!strncmp(c, "parallax_session=", 17)) {
            c += 17;
            size_t n = strcspn(c, "; ");
            if (n < size) {
                memcpy(out, c, n);
                out[n] = 0;
            }
            return;
        }
    }
}

/* sent is today's cookie (in constant time). */
static gboolean sessionMatches(const char* sent)
{
    size_t n = strlen(pushSession);
    if (!n || strlen(sent) != n)
        return FALSE;
    unsigned char diff = 0;
    for (size_t i = 0; i < n; i++)
        diff |= (unsigned char)(sent[i] ^ pushSession[i]);
    return diff == 0;
}

/* A path on this server, safe in a Location header and an attribute. */
static gboolean localPath(const char* p)
{
    if (!p || p[0] != '/' || p[1] == '/' || strlen(p) > 512)
        return FALSE;
    for (const char* c = p; *c; c++) {
        if (!g_ascii_isalnum(*c) && !strchr("/-_.~?=&%+", *c))
            return FALSE;
    }
    return TRUE;
}

/* path?query without its pin= (the address a page goes on to, signed in);
 * "/" when that isn't a plain local path. */
static char* pathWithoutPIN(const char* path, const char* query)
{
    GString* out = g_string_new(path);
    gboolean first = TRUE;
    gchar** parts = g_strsplit(query ? query : "", "&", -1);
    for (gchar** part = parts; *part; part++) {
        if (!**part || !strcmp(*part, "pin") || g_str_has_prefix(*part, "pin="))
            continue;
        g_string_append_c(out, first ? '?' : '&');
        g_string_append(out, *part);
        first = FALSE;
    }
    g_strfreev(parts);
    if (!localPath(out->str)) {
        g_string_free(out, TRUE);
        return g_strdup("/");
    }
    return g_string_free(out, FALSE);
}

/* A request to the routes above, from the link server (trusted FALSE: the
 * PIN, and the Host and Origin rules below) or from one of the browser's own
 * parallax:// pages (trusted). Not on the main loop: /browser waits for it.
 * TRUE: client's socket is someone else's now (a file transfer). */
static gboolean pushRoute(PushOut* client, const char* from, gboolean trusted, const char* method, char* target, const char* headers,
    const char* body)
{
    char accept[256] = "", type[128] = "", host[128] = "", pinHeader[64] = "", keyHeader[128] = "", origin[160] = "";
    headerValue(headers, "Accept", accept, sizeof accept);
    headerValue(headers, "Origin", origin, sizeof origin);
    headerValue(headers, "X-PS5-Key", keyHeader, sizeof keyHeader);
    headerValue(headers, "Content-Type", type, sizeof type);
    headerValue(headers, "Host", host, sizeof host);
    headerValue(headers, "X-PS5-PIN", pinHeader, sizeof pinHeader);
    char rangeHeader[128] = "";
    headerValue(headers, "Range", rangeHeader, sizeof rangeHeader);
    char* query = strchr(target, '?');
    if (query)
        *query++ = 0;
    const char* path = target;
    gboolean settingsPath = !strcmp(path, "/settings") || !strcmp(path, "/settings.json") || !strcmp(path, "/restart") || !strcmp(path, "/clear")
        || !strcmp(path, "/adblock") || !strcmp(path, "/popups") || !strcmp(path, "/gamepad") || !strcmp(path, "/update") || !strcmp(path, "/update.json");
    gboolean browserPath = !strcmp(path, "/browser") || g_str_has_prefix(path, "/browser/");
    gboolean dlmPath = !strcmp(path, "/dlm") || !strcmp(path, "/dlm.json") || !strcmp(path, "/dlm/fs") || !strcmp(path, "/dlm/icon");

    /* Every request from the network: the Host must be this PS5 by address
     * or a local name (not a site's name that DNS rebinding points here), and
     * a request with an Origin must come from a page served here. Web pages
     * in this browser reach 127.0.0.1 too: that counts for nothing. No CORS
     * anywhere, so a CORS preflight (OPTIONS) gets this refusal as well. */
    if (!trusted && !settingsRequestAllowed(host, origin)) {
        spike_log("push: refused %s %s from %s (Host \"%s\", Origin \"%s\")", method, path, from, host, origin);
        if (settingsPath || browserPath || dlmPath)
            settingsReplyJSON(client, 403, FALSE, "refused: open this page at the PS5's IP address (http://<ip>:9040/)");
        else
            pushReply(client, 403, "text/plain", "ERR refused: send requests to the PS5's IP address, not from another site\n");
        return FALSE;
    }
    if (!strcmp(method, "OPTIONS")) {
        pushReply(client, 204, "text/plain", NULL);
        return FALSE;
    }
    gboolean get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    gboolean post = !strcmp(method, "POST");
    char* url = query ? formValue(query, "url") : NULL;
    char* pin = query ? formValue(query, "pin") : NULL;
    gboolean form = post && (strstr(type, "application/x-www-form-urlencoded") || !strncmp(body, "url=", 4));
    if (post && !url && form)
        url = formValue(body, "url");
    if (post && !url) /* also curl -d <url>, which says form-urlencoded */
        url = g_strdup(body);
    if (post && form && !pin)
        pin = formValue(body, "pin");
    if (!pin && *pinHeader)
        pin = g_strdup(pinHeader);
    const char* pinNow = pushPIN;
    char cookies[1024] = "";
    headerValue(headers, "Cookie", cookies, sizeof cookies);
    sessionCookie(cookies, client->sessionSent, sizeof client->sessionSent);
    gboolean loopbackPeer = g_str_has_prefix(from, "http 127.");
    gboolean sessionOK = !trusted && !loopbackPeer && pinNow && sessionMatches(client->sessionSent);
    gboolean pinOK = !pinNow || sessionOK || (pin && !strcmp(pin, pinNow));
    if (!trusted && !sessionOK && pinNow && pin && *pin) {
        if (pinLocked(from))
            pinOK = FALSE; /* even the right one, for now */
        else if (!pinOK)
            pinWrong(from);
    }
    client->authed = !trusted && !loopbackPeer && pinNow && pinOK;
    gboolean html = strstr(accept, "text/html") != NULL;
    gboolean json = strstr(accept, "application/json") || (query && strstr(query, "format=json"));

    /* Signing in (above): with a PIN set, another device's pages ask for it
     * first; signed in, they go on. A PIN in the address (the QR code)
     * signs in too and is taken out of it. A PIN in a header or a form
     * (curl, tools/ps5open, the bookmarklet) still works on its own. */
    gboolean pagePath = get && (((!strcmp(path, "/") || !strcmp(path, "/index.html")) && !url) || !strcmp(path, "/settings")
        || !strcmp(path, "/dlm") || !strcmp(path, "/gamepad") || !strcmp(path, "/update"));
    if (!trusted && pinNow && post && !strcmp(path, "/login")) {
        char* next = formValue(body, "next");
        if (!localPath(next)) {
            g_free(next);
            next = g_strdup("/");
        }
        if (pinOK) {
            spike_log("push: %s signed in", from);
            pushReplyTo(client, 303, "text/plain", next, NULL);
        } else {
            char* page = pushLoginPage(next, !pin || !*pin ? "Enter the PIN." : pinLocked(from) ? "Too many wrong PINs: wait a minute."
                : "That PIN isn\u2019t right.", pinNow[strspn(pinNow, "0123456789")] == 0);
            pushReply(client, 403, "text/html; charset=utf-8", page);
            g_free(page);
        }
        g_free(next);
        g_free(url);
        g_free(pin);
        return FALSE;
    }
    gboolean pinInAddress = query && (g_str_has_prefix(query, "pin=") || strstr(query, "&pin="));
    if (!trusted && pinNow && pagePath && !sessionOK && (!pinOK || (pinInAddress && !loopbackPeer))) {
        char* next = pathWithoutPIN(path, query);
        if (pinOK) {
            spike_log("push: %s signed in (the PIN in the address)", from);
            pushReplyTo(client, 303, "text/plain", next, NULL);
        } else {
            char* page = pushLoginPage(next, pin && *pin ? (pinLocked(from) ? "Too many wrong PINs: wait a minute." : "That PIN isn\u2019t right.") : "",
                pinNow[strspn(pinNow, "0123456789")] == 0);
            pushReply(client, pin && *pin ? 403 : 200, "text/html; charset=utf-8", page);
            g_free(page);
        }
        g_free(next);
        g_free(url);
        g_free(pin);
        return FALSE;
    }

    if (settingsPath) {
        settingsServe(client, from, trusted, get, post, path, query, body, type, pinOK);
    } else if (dlmPath) {
        /* The download manager (dlm.c): the page itself needs no PIN (its
         * script asks for one); its data and actions (which delete, move and
         * install files on every drive) need the PIN from another device,
         * so without a PIN set up only the TV's own page can use them, as
         * the cookie import (unlike Settings, which is open without one). */
        int code = 200;
        const char* replyType = "application/json";
        char* reply = NULL;
        gboolean page = get && !strcmp(path, "/dlm");
        if (!trusted && !page && !pushPIN)
            settingsReplyJSON(client, 403, FALSE,
                "The download manager needs a PIN from another device: set one in Settings, Phone and computer");
        else if (!trusted && !page && !pinOK)
            settingsReplyJSON(client, 403, FALSE, "wrong or missing PIN");
        else if (windDownStart && post)
            settingsReplyJSON(client, 503, FALSE, "the browser is closing");
        else if (!strcmp(path, "/dlm/icon")) {
            char* data = NULL;
            gsize length = 0;
            if (get && ps5wk_dlm_icon(query, &data, &length))
                pushReplyBytes(client, "image/png", data, length);
            else
                pushReply(client, 404, "text/plain", "ERR no icon\n");
            g_free(data);
        } else if (ps5wk_dlm_serve(method, path, query, body, &code, &replyType, &reply)) {
            if (post)
                spike_log("downloads page from %s: %s %s", from, method, path);
            pushReply(client, code, replyType, reply);
        }
        g_free(reply);
    } else if (browserPath) {
        /* Tabs, bookmarks, history and simulated menu keys (browserui.c):
         * the settings' rules (the PIN, except for the PS5's own pages). */
        if (!pinOK && !trusted)
            settingsReplyJSON(client, 403, FALSE, "wrong or missing PIN");
        else if (windDownStart)
            settingsReplyJSON(client, 503, FALSE, "the browser is closing");
        else {
            int code = 200;
            char* reply = ps5wk_browser_api(method, path, query, body, &code);
            if (post)
                spike_log("browser API from %s: %s %s%s%s", from, method, path, query ? "?" : "", query ? query : "");
            pushReply(client, code, "application/json", reply);
            g_free(reply);
        }
#ifdef PS5WK_DEBUG_BUILD
    } else if (!strcmp(path, "/debug/write-test") && (get || post)) {
        /* The disk write test (above): the settings' rules. */
        if (!pinOK && !trusted)
            settingsReplyJSON(client, 403, FALSE, "wrong or missing PIN");
        else if (windDownStart && post)
            settingsReplyJSON(client, 503, FALSE, "the browser is closing");
        else
            writeTestServe(client, from, get, query, body);
    } else if (!strcmp(path, "/debug/net-test") && (get || post)) {
        /* The network fetch test (above): the settings' rules. */
        if (!pinOK && !trusted)
            settingsReplyJSON(client, 403, FALSE, "wrong or missing PIN");
        else if (windDownStart && post)
            settingsReplyJSON(client, 503, FALSE, "the browser is closing");
        else
            netTestServe(client, from, get, query, body);
#endif
    } else if (g_str_has_prefix(path, "/downloads/") && get) {
        /* A finished download, to another device: the PIN as for /open. */
        if (client->fd < 0)
            pushReply(client, 404, "text/plain", "ERR not here\n");
        else if (!pinOK)
            pushReply(client, 403, "text/plain", "ERR wrong or missing PIN\n");
        else if (serveDownloadFile(client, from, path + strlen("/downloads/"), rangeHeader, !strcmp(method, "HEAD"))) {
            g_free(url);
            g_free(pin);
            return TRUE;
        }
    } else if (!strcmp(path, "/downloads.json") && get) {
        if (!pinOK && !trusted)
            pushReply(client, 403, "application/json", "{\"ok\":false,\"error\":\"wrong or missing PIN\"}\n");
        else {
            char* list = ps5wk_downloads_finished_json();
            char* reply = g_strdup_printf("{\"ok\":true,\"downloads\":%s}\n", list);
            pushReply(client, 200, "application/json", reply);
            g_free(reply);
            g_free(list);
        }
    } else if (!strcmp(path, "/status") && get) {
        /* The page shown: the PIN as for /open, and not while private. */
        if (!pinOK && !trusted)
            pushReply(client, 403, "application/json", "{\"ok\":false,\"error\":\"wrong or missing PIN\"}\n");
        else {
            gboolean hide = hideShownFrom(trusted);
            char* shown = hide ? g_strdup("") : copyShownURI();
            char* quoted = jsonString(shown);
            char* reply = g_strdup_printf("{\"ok\":true,\"uri\":%s%s}\n", quoted, hide ? ",\"private\":true" : "");
            pushReply(client, 200, "application/json", reply);
            g_free(reply);
            g_free(quoted);
            g_free(shown);
        }
    } else if (!strcmp(path, "/cookies") && post) {
        /* Cookies log into accounts: refused unless a PIN or a key file is
         * set up. The PIN as for /open; with a key file, requests must carry
         * it in X-PS5-Key too. A key file that can't be read, or is empty,
         * refuses every import. */
        gchar* key = NULL;
        /* Not g_file_test(): its access() reports existing files as missing
         * in a title. stat() sees an unreadable one too; open() if not. */
        struct stat keyStat;
        int keyFD = open(PS5WK_COOKIE_KEY, O_RDONLY);
        gboolean keyFile = keyFD >= 0 || !stat(PS5WK_COOKIE_KEY, &keyStat);
        if (keyFD >= 0)
            close(keyFD);
        if (keyFile && g_file_get_contents(PS5WK_COOKIE_KEY, &key, NULL, NULL))
            g_strstrip(key);
        if (!pushPIN && !keyFile) {
            spike_log("push from %s: cookies refused (no PIN or cookie key set up)", from);
            pushReply(client, 403, "text/plain",
                "ERR cookie import needs a PIN (/data/ps5webkit/push-pin.txt) or a cookie key (/data/ps5webkit/push-cookie-key.txt)\n");
        } else if (!pinOK) {
            pushReply(client, 403, "text/plain", "ERR wrong or missing PIN\n");
        } else if (keyFile && (!key || !*key || strcmp(key, keyHeader))) {
            spike_log("push from %s: cookies refused (%s)", from, !key || !*key ? "unreadable or empty key file" : "wrong key");
            pushReply(client, 403, "text/plain", "ERR wrong or missing cookie key (X-PS5-Key)\n");
        } else if (windDownStart || !cookieManager) {
            pushReply(client, 503, "text/plain", "ERR the browser is closing\n");
        } else {
            char* domains = NULL;
            unsigned count = pushCookies(body, &domains);
            spike_log("push from %s: %u cookies for %s", from, count, *domains ? domains : "(none)");
            char* reply = g_strdup_printf("OK %u cookies added\n", count);
            pushReply(client, count ? 200 : 400, "text/plain", count ? reply : "ERR no usable cookies\n");
            g_free(reply);
            g_free(domains);
        }
        g_free(key);
    } else if ((!strcmp(path, "/open") && (get || post)) || (!strcmp(path, "/") && ((get && url) || post))) {
        char* uri = NULL;
        const char* error = !pinOK ? "wrong or missing PIN" : NULL;
        if (!error)
            error = pushRequest(url, from, &uri);
        int code = !error ? 200 : !pinOK ? 403 : windDownStart ? 503 : 400;
        char* reply;
        if (json && !html) {
            char* quoted = jsonString(uri ? uri : error);
            reply = g_strdup_printf("{\"ok\":%s,\"%s\":%s}\n", uri ? "true" : "false", uri ? "url" : "error", quoted);
            g_free(quoted);
        } else if (html) {
            reply = pushResultPage(uri, error);
        } else {
            reply = g_strdup_printf("%s %s\n", uri ? "OK loading" : "ERR", uri ? uri : error);
        }
        pushReply(client, code, json && !html ? "application/json" : html ? "text/html; charset=utf-8" : "text/plain; charset=utf-8", reply);
        g_free(reply);
        g_free(uri);
    } else if (!strcmp(path, "/search.json") && get && trusted) {
        /* The start page's field (parallax://start): Settings' search
         * engine, the words go after "url". */
        char* reply = g_strdup_printf("{\"url\":\"%s\"}\n", ps5wk_settings_search_url());
        pushReply(client, 200, "application/json", reply);
        g_free(reply);
    } else if (!strcmp(path, "/link.json") && get && trusted) {
        /* The start page and Settings on the PS5 (parallax://). */
        char* reply = linkJSON();
        pushReply(client, 200, "application/json", reply);
        g_free(reply);
    } else if (!strcmp(path, "/logo.png") && get) {
        gchar* data = NULL;
        gsize length = 0;
        if (g_file_get_contents("/app0/ui/parallax-logo.png", &data, &length, NULL)
            || g_file_get_contents("/data/ps5webkit/parallax-logo.png", &data, &length, NULL))
            pushReplyBytes(client, "image/png", data, length);
        else
            pushReply(client, 404, "text/plain", "ERR no logo\n");
        g_free(data);
    } else if ((!strcmp(path, "/") || !strcmp(path, "/index.html")) && get) {
        /* The bookmarklet calls the address this page was reached by. */
        gboolean hostOK = *host != 0;
        for (const char* c = host; *c; c++) {
            if (!g_ascii_isalnum(*c) && *c != '.' && *c != ':' && *c != '-')
                hostOK = FALSE;
        }
        if (!hostOK) {
            struct sockaddr_in local;
            socklen_t length = sizeof local;
            char ip[INET_ADDRSTRLEN] = "0.0.0.0";
            if (client->fd >= 0 && !getsockname(client->fd, (struct sockaddr*)&local, &length))
                inet_ntop(AF_INET, &local.sin_addr, ip, sizeof ip);
            snprintf(host, sizeof host, "%s:%d", ip, PS5WK_PUSH_PORT);
        }
        char* page = pushIndexPage(host, pushPIN && pinOK ? pushPIN : NULL, pinOK && !hideShownFrom(trusted));
        pushReply(client, 200, "text/html; charset=utf-8", page);
        g_free(page);
    } else if (!strcmp(path, "/") || !strcmp(path, "/open") || !strcmp(path, "/status") || !strcmp(path, "/cookies")) {
        pushReply(client, 405, "text/plain", "ERR method not allowed\n");
    } else {
        pushReply(client, 404, "text/plain", "ERR not found (/, /open?url=..., /status, /settings)\n");
    }
    g_free(url);
    g_free(pin);
    return FALSE;
}

static void* pushThread(void* unused)
{
    (void)unused;
    int fd = -1;
    for (unsigned attempt = 0; fd < 0; attempt++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        struct sockaddr_in address;
        memset(&address, 0, sizeof address);
        address.sin_family = AF_INET;
        address.sin_port = htons(PS5WK_PUSH_PORT);
        address.sin_addr.s_addr = htonl(pushLocalOnly ? INADDR_LOOPBACK : INADDR_ANY);
        if (fd >= 0)
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (fd >= 0 && !bind(fd, (struct sockaddr*)&address, sizeof address) && !listen(fd, 8))
            break;
        int err = errno;
        if (attempt % 30 == 0)
            spike_log("push: port %d: %s (attempt %u; trying again every 2 s)", PS5WK_PUSH_PORT, strerror(err), attempt + 1);
        if (fd >= 0)
            close(fd);
        fd = -1;
        sleep(2);
    }
    if (pushLocalOnly)
        spike_log("push: listening on 127.0.0.1:%d only (push-off: Settings with R3, nothing from the LAN)", PS5WK_PUSH_PORT);
    else
        spike_log("push: listening on TCP %d (http://<this PS5>:%d/)%s", PS5WK_PUSH_PORT, PS5WK_PUSH_PORT, pushPIN ? ", PIN required" : "");
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peerLength = sizeof peer;
        int client = accept(fd, (struct sockaddr*)&peer, &peerLength);
        if (client < 0) {
            usleep(100 * 1000);
            continue;
        }
        struct timeval timeout = { .tv_sec = 3 };
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        char from[INET_ADDRSTRLEN + 8] = "http ?";
        char ip[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip))
            snprintf(from, sizeof from, "http %s", ip);
        if (peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
            /* the address this request came to: this PS5's on the LAN */
            struct sockaddr_in local;
            socklen_t localLength = sizeof local;
            if (!getsockname(client, (struct sockaddr*)&local, &localLength))
                inet_ntop(AF_INET, &local.sin_addr, pushLastLocal, sizeof pushLastLocal);
        }
        if (!pushServe(client, from))
            close(client);
    }
    return NULL;
}

/* push-pin.txt again (Settings changed it): the PIN from now on. The old
 * string isn't freed: another thread may be comparing with it. */
static void ps5wk_push_reload_pin(void)
{
    gchar* pin = NULL;
    if (g_file_get_contents("/data/ps5webkit/push-pin.txt", &pin, NULL, NULL))
        g_strstrip(pin);
    if (pin && !*pin)
        g_clear_pointer(&pin, g_free);
    if (!g_strcmp0(pin, pushPIN)) {
        g_free(pin);
        return;
    }
    pushPIN = pin;
    sessionUpdate(); /* every device signs in again */
    spike_log("push: %s", pin ? "a new PIN" : "no PIN now");
}

/* Wrong PINs: ten from an address in
 * a minute and it waits a minute; twenty from all of them and every PIN
 * is refused for five. The link server's thread only. */
static struct {
    char from[INET_ADDRSTRLEN + 8];
    int wrong;
    gint64 since, until;
} pinTries[32];
static int pinWrongAll;
static gint64 pinAllSince, pinAllUntil;

static gboolean pinLocked(const char* from)
{
    gint64 now = g_get_monotonic_time();
    if (now < pinAllUntil)
        return TRUE;
    for (unsigned i = 0; i < G_N_ELEMENTS(pinTries); i++)
        if (!strcmp(pinTries[i].from, from))
            return now < pinTries[i].until;
    return FALSE;
}

static void pinWrong(const char* from)
{
    gint64 now = g_get_monotonic_time(), minute = 60 * G_USEC_PER_SEC;
    unsigned slot = 0;
    for (unsigned i = 0; i < G_N_ELEMENTS(pinTries); i++) {
        if (!strcmp(pinTries[i].from, from)) {
            slot = i;
            break;
        }
        if (pinTries[i].since < pinTries[slot].since)
            slot = i; /* else the oldest */
    }
    if (strcmp(pinTries[slot].from, from) || now - pinTries[slot].since > minute) {
        g_strlcpy(pinTries[slot].from, from, sizeof pinTries[slot].from);
        pinTries[slot].wrong = 0;
        pinTries[slot].since = now;
    }
    if (++pinTries[slot].wrong >= 10) {
        pinTries[slot].wrong = 0;
        pinTries[slot].until = now + minute;
        spike_log("push: ten wrong PINs from %s: refused for a minute", from);
    }
    if (now - pinAllSince > minute) {
        pinAllSince = now;
        pinWrongAll = 0;
    }
    if (++pinWrongAll >= 20) {
        pinWrongAll = 0;
        pinAllUntil = now + 5 * minute;
        spike_log("push: twenty wrong PINs in a minute: every PIN refused for five minutes");
    }
}

/* No push-pin.txt at all (never set): a random 4-digit PIN, so the phone
 * pages (the download manager needs one) work at once;
 * Settings shows it and the QR codes carry it. "No PIN" in Settings leaves
 * an empty file, which stays that way. */
static void ensurePIN(void)
{
    const char* path = "/data/ps5webkit/push-pin.txt";
    if (fileExists(path))
        return;
    unsigned char bytes[4];
    int fd = open("/dev/urandom", O_RDONLY);
    gboolean ok = fd >= 0 && read(fd, bytes, sizeof bytes) == (ssize_t)sizeof bytes;
    if (fd >= 0)
        close(fd);
    if (!ok) {
        spike_log("push: no /dev/urandom: no PIN made");
        return;
    }
    uint32_t r = (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
    char line[16];
    snprintf(line, sizeof line, "%04u\n", (unsigned)(r % 10000));
    if (g_file_set_contents(path, line, -1, NULL))
        spike_log("push: no PIN set: made one up (Settings shows it)");
}

static void pushStart(void)
{
    ensurePIN();
    if (fileExists("/data/ps5webkit/push-off")) {
        /* The PS5's own pages don't need it (parallax://, below). */
        spike_log("push: /data/ps5webkit/push-off: no link server");
        pushLocalOnly = TRUE;
        return;
    }
    gchar* pin = NULL;
    if (g_file_get_contents("/data/ps5webkit/push-pin.txt", &pin, NULL, NULL)) {
        g_strstrip(pin);
        if (*pin)
            pushPIN = pin;
        else
            g_free(pin);
    }
    sessionUpdate();
    pthread_t thread;
    if (!pthread_create(&thread, NULL, pushThread, NULL))
        pthread_detach(thread);
    else
        spike_log("push: no thread");
}

/* ---- parallax:// (README: "The browser's own pages") ----
 * The browser's own pages, served by the title itself rather than by the
 * link server:
 *   parallax://settings           Settings (the link server's /settings page)
 *   parallax://gamepad?site=<host> the button mapping (/gamepad)
 *   parallax://update             the update page (/update; updates.c)
 *   parallax://start              the start page: /data/ps5webkit/start.html,
 *       with the start-data.js and parallax-logo.png next to it
 * Their scripts call the link server's routes on their own origin
 * (/settings.json, /browser/..., /link.json), answered here without the
 * PIN: only these pages can send such requests. The scheme is display
 * isolated: only parallax: pages may link to, frame or load parallax: URLs,
 * so a web page can't reach them (the link server, which web pages in this
 * browser reach at 127.0.0.1 too, trusts no one for that). */
#define PS5WK_START_DIR "/data/ps5webkit"

typedef struct {
    char* host;
    char* method;
    char* target;
    char* headers;
    char* body;
    PushOut out;
} SchemeCall;

static void schemeCallFree(gpointer data)
{
    SchemeCall* call = data;
    g_free(call->host);
    g_free(call->method);
    g_free(call->target);
    g_free(call->headers);
    g_free(call->body);
    g_free(call->out.type);
    if (call->out.body)
        g_bytes_unref(call->out.body);
    g_free(call);
}

static void schemeFinish(WebKitURISchemeRequest* request, int status, const char* type, GBytes* body)
{
    GInputStream* stream = g_memory_input_stream_new_from_bytes(body);
    WebKitURISchemeResponse* response = webkit_uri_scheme_response_new(stream, (gint64)g_bytes_get_size(body));
    webkit_uri_scheme_response_set_status(response, (guint)status, NULL);
    webkit_uri_scheme_response_set_content_type(response, type);
    SoupMessageHeaders* headers = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
    soup_message_headers_append(headers, "Cache-Control", "no-store");
    soup_message_headers_append(headers, "X-Frame-Options", "DENY");
    soup_message_headers_append(headers, "Content-Security-Policy", "frame-ancestors 'none'");
    webkit_uri_scheme_response_set_http_headers(response, headers); /* takes them */
    webkit_uri_scheme_request_finish_with_response(request, response);
    g_object_unref(response);
    g_object_unref(stream);
}

static void schemeFinishText(WebKitURISchemeRequest* request, int status, const char* text)
{
    GBytes* body = g_bytes_new(text, strlen(text));
    schemeFinish(request, status, "text/plain; charset=utf-8", body);
    g_bytes_unref(body);
}

/* A GLib worker thread: the route, as for the link server (/browser waits
 * for the main loop, so never there). */
static void schemeRouteThread(GTask* task, gpointer source, gpointer data, GCancellable* cancellable)
{
    (void)source;
    (void)cancellable;
    SchemeCall* call = data;
    char* from = g_strdup_printf("parallax://%s", call->host);
    g_mutex_lock(&routeLock);
    pushRoute(&call->out, from, TRUE, call->method, call->target, call->headers, call->body);
    g_mutex_unlock(&routeLock);
    g_free(from);
    g_task_return_boolean(task, TRUE);
}

/* Main loop: the route's reply to the page. */
static void schemeRouteDone(GObject* source, GAsyncResult* result, gpointer data)
{
    (void)data;
    SchemeCall* call = g_task_get_task_data(G_TASK(result));
    if (call->out.body)
        schemeFinish(WEBKIT_URI_SCHEME_REQUEST(source), call->out.status, call->out.type ? call->out.type : "text/plain", call->out.body);
    else
        schemeFinishText(WEBKIT_URI_SCHEME_REQUEST(source), 500, "no reply\n");
}

/* A file of the start page's, next to start.html: TRUE if it was sent. */
static gboolean schemeStartFile(WebKitURISchemeRequest* request, const char* path)
{
    static const struct { const char* path; const char* file; const char* type; } files[] = {
        { "", "start.html", "text/html; charset=utf-8" },
        { "/", "start.html", "text/html; charset=utf-8" },
        { "/start-data.js", "start-data.js", "text/javascript; charset=utf-8" },
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(files); i++) {
        if (strcmp(path, files[i].path))
            continue;
        char* name = g_build_filename(PS5WK_START_DIR, files[i].file, NULL);
        gchar* data = NULL;
        gsize length = 0;
        if (g_file_get_contents(name, &data, &length, NULL)) {
            GBytes* body = g_bytes_new_take(data, length);
            schemeFinish(request, 200, files[i].type, body);
            g_bytes_unref(body);
        } else
            schemeFinishText(request, 404, "not found\n");
        g_free(name);
        return TRUE;
    }
    return FALSE;
}

/* Main loop (WebKit's URI scheme callback). */
static void onParallaxRequest(WebKitURISchemeRequest* request, gpointer data)
{
    (void)data;
    GUri* uri = g_uri_parse(webkit_uri_scheme_request_get_uri(request), G_URI_FLAGS_ENCODED, NULL);
    const char* host = uri ? g_uri_get_host(uri) : NULL;
    const char* path = uri ? g_uri_get_path(uri) : "";
    const char* query = uri ? g_uri_get_query(uri) : NULL;
    gboolean root = !*path || !strcmp(path, "/");
    if (!host || (strcmp(host, "settings") && strcmp(host, "gamepad") && strcmp(host, "start") && strcmp(host, "update") && strcmp(host, "downloads"))) {
        schemeFinishText(request, 404, "no such page\n");
        if (uri)
            g_uri_unref(uri);
        return;
    }
    if (!strcmp(host, "start") && schemeStartFile(request, path)) {
        g_uri_unref(uri);
        return;
    }
    /* Each page at its root is the link server's page of that name. */
    const char* route = !root ? path : !strcmp(host, "settings") ? "/settings" : !strcmp(host, "gamepad") ? "/gamepad"
        : !strcmp(host, "update") ? "/update" : !strcmp(host, "downloads") ? "/dlm" : NULL;
    if (route && !strcmp(route, "/parallax-logo.png"))
        route = "/logo.png";
    if (!route || strlen(route) + (query ? strlen(query) : 0) > 2000) {
        schemeFinishText(request, 404, "no such page\n");
        g_uri_unref(uri);
        return;
    }
    SchemeCall* call = g_new0(SchemeCall, 1);
    call->out.fd = -1;
    call->host = g_strdup(host);
    const char* method = webkit_uri_scheme_request_get_http_method(request);
    call->method = g_strdup(method && *method ? method : "GET");
    call->target = query ? g_strdup_printf("%s?%s", route, query) : g_strdup(route);
    GString* headers = g_string_new(NULL);
    SoupMessageHeaders* requestHeaders = webkit_uri_scheme_request_get_http_headers(request);
    static const char* const names[] = { "Accept", "Content-Type" };
    for (unsigned i = 0; requestHeaders && i < G_N_ELEMENTS(names); i++) {
        const char* value = soup_message_headers_get_one(requestHeaders, names[i]);
        if (value && !strpbrk(value, "\r\n"))
            g_string_append_printf(headers, "%s: %s\r\n", names[i], value);
    }
    call->headers = g_string_free(headers, FALSE);
    /* The body (POST): small, from the page's own script. */
    GString* body = g_string_new(NULL);
    GInputStream* stream = webkit_uri_scheme_request_get_http_body(request);
    if (stream) {
        char buffer[4096];
        gssize n;
        while (body->len < PS5WK_PUSH_MAX && (n = g_input_stream_read(stream, buffer, sizeof buffer, NULL, NULL)) > 0)
            g_string_append_len(body, buffer, n);
        g_object_unref(stream);
    }
    if (body->len >= PS5WK_PUSH_MAX) {
        g_string_free(body, TRUE);
        schemeCallFree(call);
        schemeFinishText(request, 413, "too large\n");
        g_uri_unref(uri);
        return;
    }
    call->body = g_string_free(body, FALSE);
    g_uri_unref(uri);
    GTask* task = g_task_new(request, NULL, schemeRouteDone, NULL);
    g_task_set_task_data(task, call, schemeCallFree);
    g_task_run_in_thread(task, schemeRouteThread);
    g_object_unref(task);
}

static void parallaxSchemeInit(void)
{
    WebKitWebContext* context = webkit_web_context_get_default();
    webkit_web_context_register_uri_scheme(context, "parallax", onParallaxRequest, NULL, NULL);
    WebKitSecurityManager* security = webkit_web_context_get_security_manager(context);
    webkit_security_manager_register_uri_scheme_as_display_isolated(security, "parallax");
    webkit_security_manager_register_uri_scheme_as_secure(security, "parallax");
}

/* Titles differ from payloads in which socket calls work (Spike 8): log
 * what WebKit's IPC needs (socketpair types, close-on-exec, pipe2). */
int __real_fcntl(int, int, ...) __attribute__((weak));
static void probeSockets(void)
{
    if (!__real_fcntl)
        return;
    static const struct { int type; const char* name; } types[] = {
        { SOCK_STREAM, "stream" }, { SOCK_SEQPACKET, "seqpacket" }, { SOCK_DGRAM, "dgram" },
    };
    char line[1024];
    int n = 0;
    for (unsigned i = 0; i < sizeof types / sizeof types[0]; i++) {
        int fds[2] = { -1, -1 };
        errno = 0;
        int rc = socketpair(AF_UNIX, types[i].type, 0, fds);
        int err = errno;
        int cloexec = -2;
        if (!rc) {
            int fl = __real_fcntl(fds[0], F_GETFL);
            int fle = errno;
            int sfl = __real_fcntl(fds[0], F_SETFL, O_NONBLOCK | (fl > 0 ? fl : 0));
            int sfle = errno;
            int one = 1;
            int nb = ioctl(fds[1], FIONBIO, &one);
            char byte;
            errno = 0;
            int dw = (int)recv(fds[1], &byte, 1, MSG_DONTWAIT);
            n += snprintf(line + n, sizeof line - n, "[recv MSG_DONTWAIT on empty: %d/%d] ", dw, errno);
            n += snprintf(line + n, sizeof line - n, "[%s: F_GETFL %d/%d F_SETFL %d/%d FIONBIO %d] ", types[i].name, fl, fle, sfl, sfle, nb);
            cloexec = fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            close(fds[0]);
            close(fds[1]);
        }
        n += snprintf(line + n, sizeof line - n, "socketpair %s rc %d errno %d (F_SETFD %d); ", types[i].name, rc, err, cloexec);
    }
    int p[2];
    errno = 0;
    int rc = pipe(p);
    n += snprintf(line + n, sizeof line - n, "pipe rc %d errno %d", rc, errno);
    spike_log("probe: %s", line);
    if (!rc) {
        n = 0;
#define PROBE(expr) do { errno = 0; int r_ = (expr); n += snprintf(line + n, sizeof line - n, "%s = %d (errno %d); ", #expr, r_, errno); } while (0)
        PROBE(fcntl(p[0], F_GETFD));
        PROBE(fcntl(p[0], F_SETFD, FD_CLOEXEC));
        PROBE(fcntl(p[0], F_GETFL));
        PROBE(fcntl(p[0], F_SETFL, O_NONBLOCK));
        PROBE(fcntl(p[0], F_GETFL));
        int one = 1;
        PROBE(ioctl(p[1], FIONBIO, &one));
        int d = fcntl(p[0], F_DUPFD, 3);
        n += snprintf(line + n, sizeof line - n, "F_DUPFD -> %d; ", d);
        if (d >= 0)
            close(d);
        close(p[0]);
        close(p[1]);
        int q[2];
        PROBE(d = dup(q[0] = 0));
        if (d > 0)
            close(d);
        PROBE(pipe2(q, O_CLOEXEC));
        if (!pipe2(q, O_NONBLOCK)) {
            close(q[0]);
            close(q[1]);
        }
#undef PROBE
        spike_log("probe: %s", line);
    }
}

/* open(), not access(): access() reports existing files as missing in a title. */
static int fileExists(const char* path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}

/* titlevdec.c: hardware video decoding (Videodec2) for the WebProcesses. */
void ps5wk_title_vdec_preload(void) __attribute__((weak));
void ps5wk_title_vdec_install(void) __attribute__((weak));
int ps5wk_title_vdec_max_size(int* width, int* height) __attribute__((weak));
/* titlelog.c: the log queue no thread waits on (CONSOLE-HEALTH.md, "Logging"). */
void ps5wk_titlelog_install(const char* dir);

/* The sampling profiler in the title (apps/common/profiler.c; WebGL's
 * ANGLE and GL driver run here, spikes/11-webgl M4): on while
 * /data/ps5webkit/title-profile exists, its first line the PS5WK_PROFILE
 * mode (empty: 1, CPU time per thread). Profiles go to
 * /data/ps5webkit/prof/title-<pid>.prof (test/prof/prof.py). Every thread
 * made through titlemem.c's pthread_create wrapper is in its table, those
 * made before this call too; threads with their own stacks (libc's path)
 * and the system libraries' own threads are not sampled. */
void ps5wk_profiler_start(const char* tag) __attribute__((weak));
static void startTitleProfiler(void)
{
    if (!ps5wk_profiler_start)
        return;
    FILE* file = fopen("/data/ps5webkit/title-profile", "r");
    if (!file)
        return;
    char mode[32] = "";
    if (!fgets(mode, sizeof mode, file))
        mode[0] = 0;
    fclose(file);
    mode[strcspn(mode, " \t\r\n")] = 0;
    setenv("PS5WK_PROFILE", mode[0] ? mode : "1", 1);
    ps5wk_profiler_start("title");
    spike_log("[prof] title profiler started, mode %s (/data/ps5webkit/title-profile)", mode[0] ? mode : "1");
}

/* The WebProcess in the title (spikes/14-webprocess-in-title, stage 1):
 * while /data/ps5webkit/inprocess-web exists, the first WebProcess runs in
 * this process (WebKit's PS5WebProcessInTitle.cpp, through the PS5 process
 * manager) instead of as an elfldr payload; later ones are payloads. Its JSC
 * runs with ps5wk-child.cpp's configureJIT settings, which then hold for the
 * whole title (one set of JSC options per process). */
int ps5wk_web_process_in_title_start(int fd, uint64_t processIdentifier);
extern int ps5wk_title_mem_exec __attribute__((weak)); /* titlemem.c (the title package; not the payload-style ELF) */
extern int ps5wk_title_web_in_process __attribute__((weak)); /* titlemem.c */
extern int ps5wk_title_access_fix __attribute__((weak)); /* titlesys.c (the title package) */

/* KEY=VALUE lines of an env file, as ps5wk-child.cpp's readEnvFile reads
 * them (comments and lines without "=" skipped; a line wins over what is
 * set already). */
static void readTitleEnvFile(const char* file)
{
    FILE* env = fopen(file, "r");
    char line[512];
    while (env && fgets(line, sizeof line, env)) {
        line[strcspn(line, "\r\n")] = 0;
        char* eq = strchr(line, '=');
        if (line[0] == '#' || !eq || (strchr(line, ' ') && strchr(line, ' ') < eq))
            continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        spike_log("[web-in-title] env %s=%s (%s)", line, eq + 1, file);
    }
    if (env)
        fclose(env);
}

/* ps5wk-child.cpp setupEnvironment() and configureJIT(), for the title's
 * environment: the in-title WebProcess gets what a payload would. Before
 * WebKit initializes JSC. Not with Safer browsing (main: pages are then
 * payloads). */
static void setUpInTitleWeb(void)
{
    /* stdout to the log as well (titlelog.c takes stderr only): the page's
     * console messages (enable-write-console-messages-to-stdout) and
     * libraries' debug output, as a payload's stdout is relayed. */
    fflush(stdout);
    /* dup2 onto fd 1 fails here (EBUSY), so stdout's FILE gets fd 2. */
    FILE* out = fdopen(STDERR_FILENO, "w");
    if (out) {
        setvbuf(out, NULL, _IOLBF, 0);
        stdout = out;
    }
    spike_log("[web-in-title] stdout to the log: %s", out ? "yes (a FILE on fd 2)" : "no");
    /* The page settings (Settings writes child.env: PS5WK_JIT, PS5WK_WASM,
     * PS5WK_PAINT_THREADS...) and debugging lines, as every payload reads
     * them; then /data/ps5webkit/inprocess-web, if there is one, for this
     * WebProcess only (e.g. JSC_useJITDump, PS5WK_SCRIPT_LIMIT_S). Read when
     * the browser starts: Settings says they apply at a browser restart. */
    readTitleEnvFile("/data/ps5webkit/child.env");
    readTitleEnvFile("/data/ps5webkit/inprocess-web");

    /* configureJIT: PS5WK_JIT=1 (all tiers), dfg, baseline or 0 (off). */
    const char* knob = getenv("PS5WK_JIT");
    const char* mode = knob && *knob ? knob : "1";
    const int off = !strcmp(mode, "0") || !strcmp(mode, "off");
    setenv("JSC_useJIT", off ? "false" : "true", 0);
    if (!strcmp(mode, "baseline"))
        setenv("JSC_useDFGJIT", "false", 0);
    if (!strcmp(mode, "baseline") || !strcmp(mode, "dfg"))
        setenv("JSC_useFTLJIT", "false", 0);
    setenv("JSC_numberOfBaselineCompilerThreads", "1", 0);
    setenv("JSC_numberOfDFGCompilerThreads", "1", 0);
    setenv("JSC_numberOfFTLCompilerThreads", "1", 0);
    const int jit = !strcmp(getenv("JSC_useJIT"), "true");
    if (jit)
        setenv("JSC_jitMemoryReservationSize", "268435456", 0);
    /* PS5WK_WASM=0 turns WebAssembly off; it needs the JIT. */
    const char* wasmKnob = getenv("PS5WK_WASM");
    setenv("JSC_useWasm", jit && !(wasmKnob && !strcmp(wasmKnob, "0")) ? "true" : "false", 0);
    /* WebAssembly functions above JSC's OMG cost limit (100000) stay in BBQ
     * for good: the PS2 emulator's biggest ones were 23.5% of its worker's
     * time there. With 2000000 they reach OMG too: fights 47-48 -> 49-50
     * frames/s and steadier (spikes/14-webprocess-in-title/stage2.md). */
    setenv("JSC_maximumOMGCandidateCost", "2000000", 0);
    if (&ps5wk_title_mem_exec)
        ps5wk_title_mem_exec = jit;
    if (&ps5wk_title_web_in_process)
        ps5wk_title_web_in_process = 1;
    /* fontconfig finds its fonts.conf with access() (titlesys.c). */
    if (&ps5wk_title_access_fix)
        ps5wk_title_access_fix = 1;
    char path[96];
    snprintf(path, sizeof path, "/system_tmp/ps5wk/audio-%d.sock", (int)getpid());
    setenv("PS5WK_AUDIO_SOCKET", path, 0);
    snprintf(path, sizeof path, "/system_tmp/ps5wk/video-%d.sock", (int)getpid());
    setenv("PS5WK_VIDEO_SOCKET", path, 0);
    setenv("WEBKIT_GST_ENABLE_HLS_SUPPORT", "1", 0);
    /* What MSE/canPlayType accept, as ps5wk-child.cpp sets it from the
     * title's answer: up to 8K with hardware decoding, else 1080p60 (the
     * software decoders' limit). A fixed 1080p here kept video players on
     * their low streams. */
    int vdecWidth = 0, vdecHeight = 0;
    const char* hwdec = getenv("PS5WK_HWDEC");
    if (ps5wk_title_vdec_max_size && ps5wk_title_vdec_max_size(&vdecWidth, &vdecHeight) && !(hwdec && !strcmp(hwdec, "0")) && vdecWidth >= 3840)
        setenv("WEBKIT_GST_VIDEO_DECODING_LIMIT", vdecWidth >= 7680 && vdecHeight >= 4320 ? "7680x4320@60" : "3840x2160@60", 0);
    else
        setenv("WEBKIT_GST_VIDEO_DECODING_LIMIT", "1920x1080@60", 0);
    spike_log("[web-in-title] video decoding: %s (up to %dx%d); MSE/canPlayType limit %s", vdecWidth ? "hardware in the title" : "software",
        vdecWidth, vdecHeight, getenv("WEBKIT_GST_VIDEO_DECODING_LIMIT"));
    mkdir("/data/ps5webkit/home/cache", 0777);
    mkdir("/data/ps5webkit/home/cache/media", 0777);
    setenv("WPE_SHELL_MEDIA_DISK_CACHE_PATH", "/data/ps5webkit/home/cache/media", 0);
    const char* dfg = getenv("JSC_useDFGJIT");
    const char* ftl = getenv("JSC_useFTLJIT");
    spike_log("[web-in-title] on (Settings: Pages in the browser process): the first WebProcess runs in the title; "
              "JIT %s (PS5WK_JIT=%s; JSC_useJIT=%s%s%s%s%s), WebAssembly %s, executable pool %s",
        jit ? "on" : "off, LLInt only", mode, getenv("JSC_useJIT"), dfg ? ", JSC_useDFGJIT=" : "", dfg ? dfg : "",
        ftl ? ", JSC_useFTLJIT=" : "", ftl ? ftl : "", getenv("JSC_useWasm"), jit ? "256 MB in direct memory" : "none");
}

/* Main-loop stalls: with pages in the title, the page's scripts and
 * layout share this thread with the browser's UI and the controller. A
 * 50 ms timer measures how late it runs: over 100 ms counts as a stall,
 * over 250 ms is logged at once, and every 60 s one line sums it up
 * ("[stall] 60 s: N over 100 ms, ..."). */
#define STALL_TICK_MS 50
static gint64 stallLast, stallWindowStart;
static unsigned stallCount, stallOver250;
static double stallTotalMS, stallMaxMS;

static gboolean stallTick(gpointer data)
{
    (void)data;
    gint64 now = g_get_monotonic_time();
    if (stallLast) {
        double late = (now - stallLast) / 1000.0 - STALL_TICK_MS;
        if (late > 100) {
            stallCount++;
            stallTotalMS += late;
            if (late > stallMaxMS)
                stallMaxMS = late;
            if (late > 250) {
                stallOver250++;
                spike_log("[stall] the main loop was blocked for %.0f ms", late);
            }
        }
    } else
        stallWindowStart = now;
    __atomic_store_n(&stallLast, now, __ATOMIC_RELAXED);
    if (now - stallWindowStart >= 60 * G_USEC_PER_SEC) {
        spike_log("[stall] 60 s: %u over 100 ms (%u over 250 ms), %.0f ms in all, longest %.0f ms; pages %s",
            stallCount, stallOver250, stallTotalMS, stallMaxMS, inTitleWeb ? "in the title" : "in payloads");
        stallCount = stallOver250 = 0;
        stallTotalMS = stallMaxMS = 0;
        stallWindowStart = now;
    }
    return G_SOURCE_CONTINUE;
}

/* Stall samples: while the main loop has not turned for 120 ms, this
 * thread samples the main thread's stack every 20 ms (SIGVTALRM, the
 * profiler's unwinder: apps/common/profiler.c, in the title package), at
 * most 160 samples a stall. A stall that ends up over 250 ms writes its
 * samples, identical stacks folded, to
 * /data/ps5webkit/prof/stalls-title-<pid>.txt and names its entry in the
 * log ("[stall] sampled #N"); test/prof/stall-sym.py symbolizes and sums
 * them up by function. On with pages in the browser process (their work
 * is what stalls the main loop there) or with /data/ps5webkit/stall-samples
 * (a file); /data/ps5webkit/no-stall-samples turns it off. Only the newest
 * STALL_FILES_KEPT files stay. The sampling path takes no lock of the C library (the main thread
 * may hold one); the report is written once the main loop turned again.
 *
 *   # stall <n> <ms> ms, <samples> samples every 20 ms, main thread CPU <ms> ms (<busy|waiting>), at <s> s
 *   S <count> <frames>     (the profiler's notation, innermost first)
 */
#define STALL_SAMPLE_AFTER_MS 120
#define STALL_SAMPLE_MS 20
#define STALL_SAMPLES 160
#define STALL_FRAMES 64
#define STALL_SAMPLES_OFF "/data/ps5webkit/no-stall-samples"
#define STALL_SAMPLES_ON "/data/ps5webkit/stall-samples"
#define STALL_FILES_KEPT 4
int ps5wk_backtrace_init(void) __attribute__((weak));
unsigned ps5wk_backtrace_context(const void* ucontext, uintptr_t* out) __attribute__((weak));
size_t ps5wk_backtrace_format(char* buffer, size_t size, const uintptr_t* pcs, unsigned n) __attribute__((weak));
void ps5wk_backtrace_refresh_jit(void) __attribute__((weak));
void ps5wk_profiler_register_self(void) __attribute__((weak));
void ps5wk_profiler_own_thread(void) __attribute__((weak));

static pthread_t stallMainThread;
static gboolean stallSampling;
static uintptr_t sampleFrames[128]; /* PS5WK_BACKTRACE_MAX */
static unsigned sampleCount;
static gint64 sampleCPU; /* the main thread's own CPU clock, us */
static int sampleDone;

typedef struct {
    unsigned count, n;
    uintptr_t pcs[STALL_FRAMES];
} StallStack;
static StallStack stallStacks[STALL_SAMPLES];
static unsigned stallStackCount, stallSampleTotal, stallReports;
static gint64 stallCPUFirst, stallCPULast;
static int stallFile = -1;

static void onStallSample(int sig, siginfo_t* info, void* context)
{
    (void)sig;
    (void)info;
    int saved = errno;
    if (pthread_equal(pthread_self(), stallMainThread)) {
        sampleCount = ps5wk_backtrace_context(context, sampleFrames);
        struct timespec ts;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        sampleCPU = (gint64)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    }
    __atomic_store_n(&sampleDone, 1, __ATOMIC_RELEASE);
    errno = saved;
}

/* The main thread (call on it): its stack can be sampled. */
static gint compareMTimeNewestFirst(gconstpointer a, gconstpointer b)
{
    struct stat sa, sb;
    time_t ta = stat(*(char* const*)a, &sa) ? 0 : sa.st_mtime;
    time_t tb = stat(*(char* const*)b, &sb) ? 0 : sb.st_mtime;
    return ta < tb ? 1 : ta > tb ? -1 : 0;
}

/* Older runs' stall files: the newest STALL_FILES_KEPT - 1 stay (this run
 * may add one). */
static void stallFilesPrune(void)
{
    GDir* dir = g_dir_open("/data/ps5webkit/prof", 0, NULL);
    if (!dir)
        return;
    GPtrArray* files = g_ptr_array_new_with_free_func(g_free);
    for (const char* name; (name = g_dir_read_name(dir));) {
        if (g_str_has_prefix(name, "stalls-title-") && g_str_has_suffix(name, ".txt"))
            g_ptr_array_add(files, g_build_filename("/data/ps5webkit/prof", name, NULL));
    }
    g_dir_close(dir);
    g_ptr_array_sort(files, compareMTimeNewestFirst);
    for (guint i = STALL_FILES_KEPT - 1; i < files->len; i++)
        unlink(g_ptr_array_index(files, i));
    g_ptr_array_free(files, TRUE);
}

static void stallSamplesSetUp(void)
{
    stallMainThread = pthread_self();
    struct stat st;
    if (!stat(STALL_SAMPLES_OFF, &st)) {
        spike_log("[stall] no stack samples (" STALL_SAMPLES_OFF ")");
        return;
    }
    if (!inTitleWeb && stat(STALL_SAMPLES_ON, &st))
        return; /* pages in their own processes: no samples unless asked */
    stallFilesPrune();
    if (!ps5wk_backtrace_init || !ps5wk_backtrace_context || !ps5wk_backtrace_format || ps5wk_backtrace_init()) {
        spike_log("[stall] no stack samples: no unwinder in this build");
        return;
    }
    if (ps5wk_profiler_register_self)
        ps5wk_profiler_register_self();
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_sigaction = onStallSample;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGVTALRM, &action, NULL)) {
        spike_log("[stall] no stack samples: sigaction failed");
        return;
    }
    stallSampling = TRUE;
}

/* One sample of the main thread's stack, folded in. */
static void stallSampleOne(void)
{
    __atomic_store_n(&sampleDone, 0, __ATOMIC_RELEASE);
    if (pthread_kill(stallMainThread, SIGVTALRM))
        return;
    for (int i = 0; i < 50 && !__atomic_load_n(&sampleDone, __ATOMIC_ACQUIRE); i++)
        g_usleep(1000);
    if (!__atomic_load_n(&sampleDone, __ATOMIC_ACQUIRE))
        return;
    unsigned n = sampleCount < STALL_FRAMES ? sampleCount : STALL_FRAMES;
    if (!stallSampleTotal++)
        stallCPUFirst = sampleCPU;
    stallCPULast = sampleCPU;
    for (unsigned i = 0; i < stallStackCount; i++) {
        StallStack* st = &stallStacks[i];
        if (st->n == n && !memcmp(st->pcs, sampleFrames, n * sizeof(uintptr_t))) {
            st->count++;
            return;
        }
    }
    StallStack* st = &stallStacks[stallStackCount++];
    st->count = 1;
    st->n = n;
    memcpy(st->pcs, sampleFrames, n * sizeof(uintptr_t));
}

/* The stall is over (the main loop turned): its samples to the file. */
static void stallSamplesEnd(double stallMS)
{
    if (stallMS < 250 || !stallSampleTotal)
        return;
    if (stallFile < 0) {
        mkdir("/data/ps5webkit/prof", 0777);
        char path[96];
        snprintf(path, sizeof path, "/data/ps5webkit/prof/stalls-title-%d.txt", (int)getpid());
        stallFile = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (stallFile < 0)
            return;
    }
    double cpuMS = (stallCPULast - stallCPUFirst) / 1000.0;
    double sampledMS = (stallSampleTotal - 1) * (double)STALL_SAMPLE_MS;
    const char* kind = sampledMS > 0 && cpuMS > sampledMS / 2 ? "busy" : "waiting";
    stallReports++;
    GString* out = g_string_new(NULL);
    g_string_append_printf(out, "# stall %u %.0f ms, %u samples every %d ms, main thread CPU %.0f ms (%s), at %.1f s\n", stallReports, stallMS,
        stallSampleTotal, STALL_SAMPLE_MS, cpuMS, kind, g_get_monotonic_time() / 1e6);
    char frames[STALL_FRAMES * 20];
    for (unsigned i = 0; i < stallStackCount; i++) {
        ps5wk_backtrace_format(frames, sizeof frames, stallStacks[i].pcs, stallStacks[i].n);
        g_string_append_printf(out, "S %u%s\n", stallStacks[i].count, frames);
    }
    ssize_t written = write(stallFile, out->str, out->len);
    (void)written;
    g_string_free(out, TRUE);
    spike_log("[stall] sampled #%u: %.0f ms, %u samples (%u stacks), main thread %s (CPU %.0f ms of %.0f): /data/ps5webkit/prof/stalls-title-%d.txt",
        stallReports, stallMS, stallSampleTotal, stallStackCount, kind, cpuMS, sampledMS, (int)getpid());
}

/* While the main loop is stuck (the 50 ms timer above can only measure a
 * stall afterwards): this thread samples the main thread's stack (above)
 * and says, at 3 s and every 5 s after, what the main thread waits in and
 * what WebGL's and WebGPU's threads are doing (WebKit, Spike 14 stage 3:
 * the in-title WebProcess's 15 s GetErrors waits). */
size_t ps5wk_main_thread_stream_wait(char* out, size_t size) __attribute__((weak));
size_t ps5wk_stream_threads_report(char* out, size_t size) __attribute__((weak));
void ps5wk_stream_threads_watch(void) __attribute__((weak));

static void* stallWatch(void* data)
{
    (void)data;
    if (ps5wk_profiler_own_thread)
        ps5wk_profiler_own_thread();
    gint64 reportedFor = 0, sampledFor = 0;
    int reports = 0;
    for (;;) {
        g_usleep(sampledFor ? STALL_SAMPLE_MS * 1000 : 50 * 1000);
        gint64 last = __atomic_load_n(&stallLast, __ATOMIC_RELAXED);
        if (!last)
            continue;
        if (sampledFor && last != sampledFor) {
            stallSamplesEnd((last - sampledFor) / 1000.0 - STALL_TICK_MS);
            sampledFor = 0;
        }
        double stuck = (g_get_monotonic_time() - last) / 1e6;
        if (stallSampling && stuck * 1000 >= STALL_SAMPLE_AFTER_MS) {
            if (!sampledFor) {
                sampledFor = last;
                stallStackCount = stallSampleTotal = 0;
                if (ps5wk_backtrace_refresh_jit)
                    ps5wk_backtrace_refresh_jit();
            }
            if (stallSampleTotal < STALL_SAMPLES)
                stallSampleOne();
        }
        if (stuck < 3) {
            reports = 0;
            continue;
        }
        if (reportedFor == last && stuck < 3 + 5.0 * reports)
            continue;
        if (reportedFor != last)
            reports = 0;
        reportedFor = last;
        reports++;
        char waits[256] = "", threads[768] = "";
        if (ps5wk_main_thread_stream_wait)
            ps5wk_main_thread_stream_wait(waits, sizeof waits);
        if (ps5wk_stream_threads_report)
            ps5wk_stream_threads_report(threads, sizeof threads);
        spike_log("[stall] the main loop has not turned for %.1f s: %s; %s", stuck, waits[0] ? waits : "?",
            threads[0] ? threads : "stream threads not watched (pages in their own processes)");
    }
    return NULL;
}

/* Did the last run end in a crash? The crash handler appends to
 * crash-title.txt; each start touches title-started. A report written after
 * the last start is that run's crash. */
/* Test knob: /data/ps5webkit/crash-title-test, read at start, makes the
 * title fault 10 s later (a null write on a thread of its own), to check that
 * the crash report reaches the log and crash-title.txt (stack line included)
 * and that the title ends after it. Delete the knob after: every start
 * crashes while it is there. POST /restart?scope=crash with pages in the
 * browser process does the same, 1 s after the reply. Development builds
 * only (PS5WK_DEBUG_BUILD). */
#ifdef PS5WK_DEBUG_BUILD
/* Three calls deep, so the report's stack line has return addresses of ours. */
static __attribute__((noinline)) int crashTestDepth(volatile int* target, int depth)
{
    /* Through a volatile pointer: real calls, not a loop the compiler made. */
    int (*volatile next)(volatile int*, int) = crashTestDepth;
    if (depth)
        return next(target, depth - 1) + 1;
    *target = 1;
    return 0;
}

static void* crashTestThread(void* data)
{
    sleep(GPOINTER_TO_UINT(data));
    spike_log("crash test: a null write, three calls deep");
    crashTestDepth((volatile int*)NULL, 3);
    return NULL;
}

/* The title faults in seconds, on a thread of its own. FALSE: no thread. */
static gboolean crashTitleIn(unsigned seconds, const char* why)
{
    pthread_t thread;
    spike_log("crash test: the title faults in %u s (%s)", seconds, why);
    if (pthread_create(&thread, NULL, crashTestThread, GUINT_TO_POINTER(seconds)))
        return FALSE;
    pthread_detach(thread);
    return TRUE;
}

static void startCrashTest(void)
{
    struct stat knob;
    if (!stat("/data/ps5webkit/crash-title-test", &knob))
        crashTitleIn(10, "/data/ps5webkit/crash-title-test");
}
#endif

static gboolean titleCrashedLastRun(void)
{
    struct stat crash, started;
    gboolean crashed = !stat("/data/ps5webkit/crash-title.txt", &crash) && !stat("/data/ps5webkit/title-started", &started)
        && crash.st_mtime >= started.st_mtime;
    int fd = open("/data/ps5webkit/title-started", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        (void)!write(fd, "1\n", 2);
        close(fd);
    }
    return crashed;
}

int main(int argc, char** argv)
{
    /* Before the unjail in spike_title_init (PS5VR: libSceVideodec2 does
     * not load after it). */
    if (ps5wk_title_vdec_preload)
        ps5wk_title_vdec_preload();
    ps5wk_titlelog_install("/data/ps5webkit");
    spike_title_init("ps5browser", LOG_HOST, LOG_PORT);
    /* Before WebKit (WTF chains its handlers to these). A crash used to end
     * the title without a word; the report also goes straight to a file. */
    const gboolean lastRunCrashed = titleCrashedLastRun();
    ps5wk_crash_guard_report_file("/data/ps5webkit/crash-title.txt");
    ps5wk_crash_guard_install("title");
#ifdef PS5WK_DEBUG_BUILD
    startCrashTest();
#endif
    loadStart = g_get_monotonic_time();
    startedAt = g_get_real_time() / G_USEC_PER_SEC;
    signal(SIGPIPE, SIG_IGN);
    // WebKit, GLib and the child payloads (relayed) log to stderr: titlelog.c
    // made it a pipe into its queue. Only without it (spike_log_fd: the old
    // blocking connection) is stderr pointed at the log socket.
    if (spike_log_fd >= 0 && dup2(spike_log_fd, 2) != 2) {
        /* A title can't dup2 (EPERM; fd 2 can't be reused either): point
         * libc's stderr stream at the log socket instead. */
        int err = errno;
        FILE* log = fdopen(spike_log_fd, "w");
        if (log)
            stderr = log;
        spike_log("dup2(log, stderr) failed (errno %d): stderr is %s", err, log ? "an fdopen() stream on the log socket" : "lost");
    }
    setvbuf(stderr, NULL, _IOLBF, 0);
    g_log_set_default_handler(logHandler, NULL);
    spike_log("ps5browser: WPE WebKit %u.%u.%u, pid %d, build %s", webkit_get_major_version(), webkit_get_minor_version(),
        webkit_get_micro_version(), (int)getpid(), ps5wk_title_build_id ? ps5wk_title_build_id() : "(payload)");
    spike_notify("Parallax Browser starting");
    /* The runtime files (fonts, certificates, ICU data, the start page) from
     * the title folder into /data/ps5webkit, before anything reads them. */
    {
        char why[200];
        gboolean refused = FALSE;
        int installed = ps5wk_runtime_install(why, sizeof why, &refused);
        /* Folders a payload (root) made that the title can't write in
         * (GitHub issue 3): the restart helper opens them, then again. Only
         * a refusal in /data/ps5webkit: a repair can't help with /app0. */
        char locked[200] = "";
        if (refused || ps5wk_data_locked(locked, sizeof locked)) {
            spike_log("runtime: /data/ps5webkit refuses the title (%s): repairing", refused ? why : locked);
            spike_notify("Parallax Browser is repairing its files...");
            char repairWhy[120];
            if (ps5wk_data_repair(repairWhy, sizeof repairWhy) < 0) {
                spike_log("runtime: repair failed: %s", repairWhy);
                if (installed < 0) {
                    g_strlcat(why, "; the repair failed: ", sizeof why);
                    g_strlcat(why, repairWhy, sizeof why);
                }
            } else if (installed < 0)
                installed = ps5wk_runtime_install(why, sizeof why, NULL);
        }
        if (installed < 0) {
            char message[300];
            snprintf(message, sizeof message, "Parallax Browser couldn't install its files: %s", why);
            spike_notify(message);
        }
    }
    memLog("main");
    startTitleProfiler();
    if (ps5wk_heapprof_start)
        ps5wk_heapprof_start();
    if (ps5wk_title_check_imports) {
        static char names[1024];
        unsigned total = 0;
        unsigned missing = ps5wk_title_check_imports(names, sizeof names, &total);
        spike_log("imports: %u of %u NULL%s%s", missing, total, missing ? ": " : "", names);
    }
    probeSockets();
    if (ps5wk_title_vdec_install)
        ps5wk_title_vdec_install();

    mkdir("/data/ps5webkit", 0777);
    mkdir("/data/ps5webkit/home", 0777);
    setenv("HOME", "/data/ps5webkit/home", 0);
    setenv("XDG_RUNTIME_DIR", "/data/ps5webkit/home", 0);
    setenv("GIO_USE_VFS", "local", 0);
    setenv("ICU_DATA", "/data/ps5webkit/share/icu", 0);
    setenv("XDG_DATA_DIRS", "/data/ps5webkit/share", 0); /* share/mime/globs2 */
    setenv("GSETTINGS_BACKEND", "memory", 0);
    /* Temporary files (g_get_tmp_dir; WebKit's content filter compiler
     * writes its NFAs there): there is no /tmp for a title. */
    mkdir("/data/ps5webkit/home/tmp", 0777);
    setenv("TMPDIR", "/data/ps5webkit/home/tmp", 0);
    g_io_openssl_load(NULL);
    /* JavaScriptCore in this process runs the ad blocker's list converter
     * (adblock.c) and nothing else: no JIT in a title. Read when WebKit
     * initializes JSC (the web context below); the WebProcesses do not see
     * this environment. */
    /* Pages in the browser process (spikes/14-webprocess-in-title): on
     * unless Settings turned it off (no-pages-in-browser), never with
     * Safer browsing, which keeps pages apart from the browser, and never
     * with GPU compositing off (no-compositing). The CPU path's renderer
     * (WebKit's NonCompositedFrameRenderer) schedules each rendering update
     * with a WebCore RunLoopObserver, which only WTF's own RunLoop::run()
     * fires: a payload WebProcess runs that loop, the title runs
     * g_main_loop_run, so in the title nothing was ever painted and every
     * page stayed black (2026-11-26). The CPU path is also what one turns
     * to when the GPU path misbehaves, so it runs the way it always has.
     * The pages-in-browser file that turned it on while it was off by
     * default is no longer read. */
    const gboolean pagesInBrowserOff = fileExists("/data/ps5webkit/no-pages-in-browser");
    const gboolean saferBrowsingOn = fileExists("/data/ps5webkit/safer-browsing");
    const gboolean compositingOff = fileExists("/data/ps5webkit/no-compositing");
    inTitleWeb = !pagesInBrowserOff && !saferBrowsingOn && !compositingOff;
    if (!inTitleWeb)
        spike_log("[web-in-title] off: pages run in payload WebProcesses, because%s%s%s%s%s",
            pagesInBrowserOff ? " Settings has Pages in the browser process off (no-pages-in-browser)" : "",
            pagesInBrowserOff && (saferBrowsingOn || compositingOff) ? ";" : "",
            saferBrowsingOn ? " Safer browsing is on (pages are kept apart from the browser)" : "",
            saferBrowsingOn && compositingOff ? ";" : "",
            compositingOff ? " GPU compositing is off (no-compositing: pages drawn on the CPU need a process of their own)" : "");
    if (inTitleWeb) {
        /* WebKit reads no-compositing each time a page gets a drawing area,
         * and the in-title WebProcess lasts the whole run: a tab opened after
         * Settings wrote the file would take the CPU path here, in the title,
         * and stay black. The change waits for the browser restart, as
         * Settings says: compositing stays on for this run. */
        if (ps5wk_compositing_set_override)
            ps5wk_compositing_set_override(1);
        setUpInTitleWeb();
        /* Which stream message each WebGL/WebGPU thread is in, for the
         * stall report: two clock reads a message, so only in this mode. */
        if (ps5wk_stream_threads_watch)
            ps5wk_stream_threads_watch();
    } else
        setenv("JSC_useJIT", "false", 0);
    /* Whose data: before anything reads it (README: "Users and storage"). */
    ps5wk_profile_init();
    /* The values in use until something restarts (the settings page). */
    ps5wk_settings_init("/data/ps5webkit", ps5wk_profile_dir(), pushNormalize);
    ps5wk_settings_set_pages_in_browser(inTitleWeb);

#ifdef PS5WK_DEBUG_BUILD
    /* open(), not access(): access() said no for an existing file here. */
    int flag = open("/data/ps5webkit/debug-screenshot", O_RDONLY);
    if (flag >= 0)
        close(flag);
    screenshots = flag >= 0 || g_getenv("PS5WK_SCREENSHOT");
    if (flag >= 0) {
        gchar* knob = NULL;
        if (g_file_get_contents("/data/ps5webkit/debug-screenshot", &knob, NULL, NULL) && strstr(knob, "series=")
            && sscanf(strstr(knob, "series=") + 7, "%ux%u", &seriesInterval, &seriesCount) == 2)
            spike_log("debug screenshots: a series every %u ms, %u per test URL", seriesInterval, seriesCount);
        g_free(knob);
    }
    if (screenshots) {
        mkdir(SHOT_DIR, 0777);
        GDir* dir = g_dir_open(SHOT_DIR, 0, NULL);
        for (const char* name; dir && (name = g_dir_read_name(dir));) {
            char* path = g_build_filename(SHOT_DIR, name, NULL);
            unlink(path);
            g_free(path);
        }
        if (dir)
            g_dir_close(dir);
        setenv("PS5WK_SCREENSHOT_DIR", SHOT_DIR, 1);
        spike_log("debug screenshots on: %s", SHOT_DIR);
    }
#endif

    GError* error = NULL;
    display = wpe_display_ps5_new();
    wpe_display_ps5_set_child_elf(WPE_DISPLAY_PS5(display), "/app0/ps5wk-child.elf");
    if (!wpe_display_connect(display, &error)) {
        SPIKE_FAIL("display", "%s", error ? error->message : "?");
        return 1;
    }
    wpe_display_set_primary(display);
    SPIKE_PASS("display", "PS5 display connected");
    if (inTitleWeb && wpe_process_manager_get_default())
        wpe_process_manager_ps5_set_web_in_title(wpe_process_manager_get_default(), ps5wk_web_process_in_title_start);
    memLog("display connected");
    /* The WebProcesses' audio (ps5audiosink) is played here with sceAudioOut
     * (apps/common/ps5audioserver.c). /data/ps5webkit/audio-null (a file):
     * consume it silently instead, for log-only runs. */
    /* Log-only runs: /data/ps5webkit/audio-null (no sceAudioOut) or
     * /data/ps5webkit/audio-silent (sceAudioOut at volume 0). */
    int audioMode = fileExists("/data/ps5webkit/audio-null") ? PS5WK_AUDIO_NULL
        : fileExists("/data/ps5webkit/audio-silent") ? PS5WK_AUDIO_SILENT : PS5WK_AUDIO_SCE;
    ps5wk_audio_server_start(audioMode);
    int selftest = fileExists("/data/ps5webkit/audio-selftest");
    spike_log("audio: server started (%s); self-test file: %s",
        audioMode == PS5WK_AUDIO_NULL ? "null output" : audioMode == PS5WK_AUDIO_SILENT ? "sceAudioOut, volume 0" : "sceAudioOut",
        selftest ? "present" : "absent");
    if (selftest)
        ps5wk_audio_server_selftest();

    /* Every WebProcess is a payload that costs ~300 of the system's 8192 CPU
     * page tables (README: findings). WebKit kept each page's process alive
     * (back/forward cache, process cache): 6 payloads after 3 sites. Without
     * them only the current page's process and one prewarmed one live. */
    webkit_web_context_set_cache_model(webkit_web_context_get_default(), WEBKIT_CACHE_MODEL_DOCUMENT_BROWSER);
    parallaxSchemeInit(); /* before the first page: Settings and the start page */
    WebKitSettings* settings = webkit_settings_new_with_settings(
        "enable-page-cache", FALSE,
        "enable-spatial-navigation", TRUE,
        /* Script may ask for a window at any time: WebKit then asks the
         * browser about every one (browserui.c onCreate), which blocks those
         * without a press and says so, or lets an allowed site have them
         * (popups.c). Left off, WebKit drops them in the WebProcess and the
         * browser never hears of them. */
        "javascript-can-open-windows-automatically", TRUE,
        /* Page console messages and uncaught exceptions go to the WebProcess
         * stdout, which the title relays to its log ([webN] lines). */
        "enable-write-console-messages-to-stdout", TRUE,
        "user-agent", "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Safari/605.1.15",
        NULL);
    /* screen.orientation: Safari on the Mac has it (WebKit turns it on for
     * Apple ports only) and pages that see the Safari user agent call
     * screen.orientation.addEventListener without checking; the throw stopped
     * their scripts before videos and animations started. */
    WebKitFeatureList* features = webkit_settings_get_all_features();
    WebKitFeature* orientation = webkit_feature_list_find(features, "ScreenOrientationAPI");
    if (orientation)
        webkit_settings_set_feature_enabled(settings, orientation, TRUE);
    spike_log("settings: Screen Orientation API %s", orientation ? "on" : "not found");
    /* Hidden pages (live background tabs, browserui.c): timers throttled and
     * CSS animations suspended, as WebKit does for hidden pages on its other
     * ports (both off for WPE by default). */
    static const char* const hiddenPageFeatures[] = { "HiddenPageDOMTimerThrottling", "HiddenPageCSSAnimationSuspension" };
    for (unsigned i = 0; i < G_N_ELEMENTS(hiddenPageFeatures); i++) {
        WebKitFeature* feature = webkit_feature_list_find(features, hiddenPageFeatures[i]);
        if (feature)
            webkit_settings_set_feature_enabled(settings, feature, TRUE);
        spike_log("settings: %s %s", hiddenPageFeatures[i], feature ? "on" : "not found");
    }
    webkit_feature_list_unref(features);
#ifdef PS5WK_DEBUG_BUILD
    /* /data/ps5webkit/debug-user-agent: its first line replaces the user
     * agent, to see what a site serves another browser. */
    {
        gchar* agent = NULL;
        if (g_file_get_contents("/data/ps5webkit/debug-user-agent", &agent, NULL, NULL)) {
            agent[strcspn(agent, "\r\n")] = 0;
            if (*agent) {
                webkit_settings_set_user_agent(settings, agent);
                spike_log("settings: user agent from /data/ps5webkit/debug-user-agent: %s", agent);
            }
            g_free(agent);
        }
    }
#endif
    char* websiteData = g_build_filename(ps5wk_profile_dir(), "browser", "data", NULL);
    char* websiteCache = g_build_filename(ps5wk_profile_dir(), "browser", "cache", NULL);
    char* cookieFile = g_build_filename(websiteData, "cookies.sqlite", NULL);
    WebKitNetworkSession* session = webkit_network_session_new(websiteData, websiteCache);
    networkSession = session;
    /* Without this WPE keeps cookies in memory only: every site logged out
     * and YouTube's consent dialog back after each restart. */
    cookieManager = webkit_network_session_get_cookie_manager(session);
    webkit_cookie_manager_set_persistent_storage(cookieManager, cookieFile, WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    g_free(cookieFile);
    g_free(websiteCache);
    g_free(websiteData);
    /* A TV browser: media may start without a gesture (YouTube, players
     * that autoplay; the pad's X is not always on the video). */
    WebKitWebsitePolicies* policies = webkit_website_policies_new_with_policies("autoplay", WEBKIT_AUTOPLAY_ALLOW, NULL);
    webView = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW,
        "display", display,
        "settings", settings,
        "network-session", session,
        "website-policies", policies,
        NULL));
    ps5wk_connect_web_view(webView);
    applyWebContentSettings();
    ps5wk_gamepad_init(WPE_DISPLAY_PS5(display));
    ps5wk_vr_init(display, webView);
    /* After View in VR: the browser's button handler chains it. */
    ps5wk_browser_init(display, webView);
    ps5wk_downloads_init(WPE_DISPLAY_PS5(display), session);
    ps5wk_files_init(WPE_DISPLAY_PS5(display));
    ps5wk_adblock_init(webView);
    ps5wk_popups_init();
    ps5wk_updates_init(WPE_DISPLAY_PS5(display));
    siteQuirksInit(webView);
#ifdef PS5WK_DEBUG_BUILD
    debugDialogsInit(webView);
    debugUserScriptInit(webView);
#endif
    wpe_display_ps5_set_perf_overlay_callback(WPE_DISPLAY_PS5(display), onPerfOverlayToggled, NULL);

    memLog("web view created");
    g_timeout_add_seconds(60, memTimer, NULL);

    char* start = startURLFromLaunch(argc, argv);
    char* home = homeURL();
#ifdef PS5WK_DEBUG_BUILD
    if (readTestURLs()) {
        if (start)
            spike_log("test URL list wins over the start URL %s", start);
        ps5wk_browser_start(NULL, home, TRUE);
        loadNextTestURL();
    } else
#endif
    {
        /* The saved tabs come back; a start link opens in a new tab. After
         * a crash, the start page does (in a new tab): the shown page may
         * be what crashed the browser (pages in the browser process), and
         * loading it again would crash it at every start. */
        if (lastRunCrashed && !start) {
            spike_log("browser: the last run crashed; the start page in a new tab, the saved tabs kept unloaded");
            start = g_strdup(home);
        }
        loadStart = g_get_monotonic_time();
        ps5wk_browser_start(start, home, FALSE);
    }
    g_free(home);

    g_free(start);
    pthread_t control;
    if (!pthread_create(&control, NULL, controlThread, NULL))
        pthread_detach(control);
    pushStart();
    GMainLoop* loop = g_main_loop_new(NULL, FALSE);
    mainLoop = loop;
    g_timeout_add(STALL_TICK_MS, stallTick, NULL);
    stallSamplesSetUp();
    {
        pthread_t watcher;
        if (!pthread_create(&watcher, NULL, stallWatch, NULL))
            pthread_detach(watcher);
    }
    g_main_loop_run(loop);
    /* No child upload may be cut off by the SIGKILL that follows main. */
    wpe_process_manager_ps5_quiesce(5000);
    ps5wk_vr_stop(TRUE, "main loop ended");
    ps5wk_audio_server_stop();
    /* Restart browser, after the wind-down: title_exit.c launches the title
     * again only if the launcher still sees this title in front. */
    if (spike_title_relaunch && spike_title_relaunch[0]) {
        char reply[160];
        if (!launcherAsk("status\n", reply, sizeof reply) || strncmp(reply, "OK ", 3) || !strstr(reply, spike_title_relaunch)) {
            spike_log("settings: no restart after all (launcher status \"%s\")", reply);
            spike_title_relaunch[0] = 0;
        }
    }
    return 0;
}
