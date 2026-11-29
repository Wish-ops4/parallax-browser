/*
 * Torrents (ps5browser): see torrents.h and port/webkit/TORRENT-PLAN.md.
 *
 * One worker thread ("ps5-torrents") does all the talking to the daemon,
 * which can take seconds (starting it, or waiting out a copy that is
 * ending): commands from the main loop come in on a queue, and every
 * 1-15 s it asks for the list (/api/torrents), or reads torrents.json
 * while the daemon isn't running, and hands a new snapshot to the main
 * loop when it changed. Results and snapshots reach the main loop through
 * g_idle_add; the main loop's copies (the list, the asks) are only touched
 * there.
 *
 * Starting the daemon: wpe-ps5's run_task_elf sends /app0/parallax-torrent.elf
 * to elfldr (task "torrent"); the payload outlives the title, and its log
 * lines come back tagged [torrent] while the title runs. It is ready once
 * its port file is there and /api/status answers as the daemon
 * (ps5torrent_connect). A copy that is ending answers an add with 503: the
 * worker waits until it is gone (its port file removed) and starts a new
 * one, which waits for the old one's lock itself.
 */
#define SPIKE_NAME "ps5browser"
#include "common/spike.h"
#include "torrents.h"
#include "minijson.h"
#include "../common/ps5torrent.h"

#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wpe/ps5/wpe-ps5.h>

#define START_WAIT_S 50   /* the daemon's port file and API, once sent (it may wait 30 s for a copy ending) */
#define GONE_WAIT_S 30    /* a copy that is ending: its port file goes first, then up to 20 s of resume data */
#define ASKS_MAX 8
#define FIRST_LOOK_S 5    /* after the title starts: unfinished torrents from before start the daemon */

typedef struct {
    char* method;
    char* path;
    char* body;
    gboolean start; /* start the daemon if it isn't running */
    PS5WKTorrentDone done;
    gpointer user;
    /* the result */
    int status;
    char* reply;
    char* why;
    gboolean maybeDone; /* an attempt got no answer: the daemon may have done it */
} Command;

static void (*onChanged)(void);
static GAsyncQueue* queue;
static GThread* worker;
static Command pollNow; /* pushed to wake the worker for a poll */
static gint pollQueued;  /* pollNow is in the queue: not pushed again */

static void wakeWorker(void)
{
    if (g_atomic_int_compare_and_exchange(&pollQueued, 0, 1))
        g_async_queue_push(queue, &pollNow);
}

/* The main loop's view. */
static GPtrArray* torrents; /* PS5WKTorrent*, newest first */
static gboolean running;
static GPtrArray* asks;     /* PS5WKTorrentAsk* */
static unsigned nextAsk = 1;

/* Shared with the worker and the relay thread. */
static gint launched;  /* a copy this title sent is running (or starting) */
static gint starting;  /* the worker waits for one to come up */
static gpointer drawnAt; /* monotonic us (as a pointer, for g_atomic_pointer): the rows were drawn */
static GMutex lastLineLock;
static char lastLine[200]; /* the daemon's last output line (why it ended) */

/* ---------------------------------------------------------------- the settings */

/* The browser's torrent settings: the console's, not a PS5 user's (one
 * daemon for them all), in /data/ps5webkit/torrents.ini. Those the daemon
 * uses are its own (settings.json), which its LAN page can change too: a
 * change made here is sent to it (when it next answers, if it isn't
 * running: "pending"), and otherwise the browser takes what the daemon has
 * each time it connects and while the settings are shown. "Torrents" and
 * "keep running" are the browser's alone. */
#define SETTINGS_FILE "/data/ps5webkit/torrents.ini"

typedef struct {
    gboolean enabled;     /* off: .torrent files are saved as files, magnet links refused, the daemon not started */
    gboolean keepRunning; /* off: /api/quit when the browser closes */
    int downKiB, upKiB;   /* KiB/s, 0: no limit */
    gboolean seed;
    double seedRatio;     /* 0: no limit */
    int seedMinutes;      /* 0: no limit */
    gboolean dht, upnp;
    char encryption[12];  /* "enabled" (preferred), "forced", "disabled" */
    char games[8];        /* while a game runs: "slow", "pause", "on" */
    gboolean notify;      /* a PS5 notification when a torrent finishes and the browser isn't in front */
    int peerPort;         /* 0: the daemon's own (picked at random at its first start) */
    gboolean portReset;   /* set back to 0 after one was set: the daemon picks a new one (sent once) */
    gboolean pending;     /* changed here and not yet taken by the daemon (sent when it next answers) */
    char folder[600];     /* the daemon's save_path: the browser's default download folder ("" not known yet; not saved) */
} Settings;

static const Settings defaults = { TRUE, TRUE, 0, 0, TRUE, 1.0, 24 * 60, TRUE, TRUE, "enabled", "slow", TRUE, 0, FALSE, FALSE, "" };
static GMutex settingsLock; /* settings, serial, service */
static Settings settings;
static gboolean settingsLoaded;
static guint settingsSerial = 1; /* changed: sent again */
static gint lookAgain;           /* turned on: unfinished torrents start the daemon, as at start */
static gint wantStatus;          /* the settings are shown: /api/status again */

/* What /api/status said last (the settings show it). */
static struct {
    gboolean known;
    int apiPort, peerPort, dhtNodes;
    char version[32];
    char game[32]; /* the app in front the daemon slows down for: "" none */
    gboolean lan;  /* its LAN page is reachable (no push-off at its start) */
    gboolean lanPin; /* and a PIN is set (the page works) */
    gint64 at; /* monotonic us */
} service;

static void loadSettingsLocked(void)
{
    settings = defaults;
    settingsLoaded = TRUE;
    GKeyFile* file = g_key_file_new();
    if (g_key_file_load_from_file(file, SETTINGS_FILE, G_KEY_FILE_NONE, NULL)) {
        GError* error = NULL;
#define BOOL_KEY(key, field)                                         \
    do {                                                             \
        gboolean v = g_key_file_get_boolean(file, "torrents", key, &error); \
        if (!error)                                                  \
            settings.field = v;                                      \
        g_clear_error(&error);                                       \
    } while (0)
#define INT_KEY(key, field, lo, hi)                                  \
    do {                                                             \
        int v = g_key_file_get_integer(file, "torrents", key, &error); \
        if (!error)                                                  \
            settings.field = CLAMP(v, lo, hi);                       \
        g_clear_error(&error);                                       \
    } while (0)
        BOOL_KEY("enabled", enabled);
        BOOL_KEY("keep-running", keepRunning);
        INT_KEY("download-limit-kib", downKiB, 0, 1024 * 1024);
        INT_KEY("upload-limit-kib", upKiB, 0, 1024 * 1024);
        BOOL_KEY("seed", seed);
        double ratio = g_key_file_get_double(file, "torrents", "seed-ratio", &error);
        if (!error)
            settings.seedRatio = CLAMP(ratio, 0, 1000);
        g_clear_error(&error);
        INT_KEY("seed-minutes", seedMinutes, 0, 60 * 24 * 365);
        BOOL_KEY("dht", dht);
        BOOL_KEY("upnp", upnp);
        char* enc = g_key_file_get_string(file, "torrents", "encryption", NULL);
        if (enc && (!strcmp(enc, "enabled") || !strcmp(enc, "forced") || !strcmp(enc, "disabled")))
            snprintf(settings.encryption, sizeof settings.encryption, "%s", enc);
        g_free(enc);
        char* games = g_key_file_get_string(file, "torrents", "games", NULL);
        if (games && (!strcmp(games, "slow") || !strcmp(games, "pause") || !strcmp(games, "on")))
            snprintf(settings.games, sizeof settings.games, "%s", games);
        g_free(games);
        BOOL_KEY("notify", notify);
        INT_KEY("peer-port", peerPort, 0, 65535);
        BOOL_KEY("peer-port-reset", portReset);
        BOOL_KEY("pending", pending);
#undef BOOL_KEY
#undef INT_KEY
    }
    g_key_file_unref(file);
}

static Settings currentSettings(guint* serial)
{
    g_mutex_lock(&settingsLock);
    if (!settingsLoaded)
        loadSettingsLocked();
    Settings s = settings;
    if (serial)
        *serial = settingsSerial;
    g_mutex_unlock(&settingsLock);
    return s;
}

static void writeSettingsFile(const Settings* s);
static GMutex saveLock;

/* torrents.ini from the settings now: the main loop and the worker both
 * save, and the last to write has the latest. */
static void saveSettings(void)
{
    g_mutex_lock(&saveLock);
    Settings s = currentSettings(NULL);
    writeSettingsFile(&s);
    g_mutex_unlock(&saveLock);
}

static void writeSettingsFile(const Settings* s)
{
    GKeyFile* file = g_key_file_new();
    g_key_file_set_boolean(file, "torrents", "enabled", s->enabled);
    g_key_file_set_boolean(file, "torrents", "keep-running", s->keepRunning);
    g_key_file_set_integer(file, "torrents", "download-limit-kib", s->downKiB);
    g_key_file_set_integer(file, "torrents", "upload-limit-kib", s->upKiB);
    g_key_file_set_boolean(file, "torrents", "seed", s->seed);
    g_key_file_set_double(file, "torrents", "seed-ratio", s->seedRatio);
    g_key_file_set_integer(file, "torrents", "seed-minutes", s->seedMinutes);
    g_key_file_set_boolean(file, "torrents", "dht", s->dht);
    g_key_file_set_boolean(file, "torrents", "upnp", s->upnp);
    g_key_file_set_string(file, "torrents", "encryption", s->encryption);
    g_key_file_set_string(file, "torrents", "games", s->games);
    g_key_file_set_boolean(file, "torrents", "notify", s->notify);
    g_key_file_set_integer(file, "torrents", "peer-port", s->peerPort);
    if (s->portReset)
        g_key_file_set_boolean(file, "torrents", "peer-port-reset", TRUE);
    if (s->pending)
        g_key_file_set_boolean(file, "torrents", "pending", TRUE);
    gsize length = 0;
    char* text = g_key_file_to_data(file, &length, NULL);
    GError* error = NULL;
    if (!g_file_set_contents(SETTINGS_FILE, text, (gssize)length, &error)) {
        spike_log("[torrents] %s couldn't be written: %s", SETTINGS_FILE, error ? error->message : "?");
        g_clear_error(&error);
    } else
        chmod(SETTINGS_FILE, 0666);
    g_free(text);
    g_key_file_unref(file);
}

/* The daemon's settings for s, one "key":value each (NULL-terminated). */
static char** daemonSettingsPieces(const Settings* s)
{
    char ratio[32];
    g_ascii_formatd(ratio, sizeof ratio, "%.2f", s->seedRatio);
    GPtrArray* out = g_ptr_array_new();
    g_ptr_array_add(out, g_strdup_printf("\"download_limit\":%lld", (long long)s->downKiB * 1024));
    g_ptr_array_add(out, g_strdup_printf("\"upload_limit\":%lld", (long long)s->upKiB * 1024));
    g_ptr_array_add(out, g_strdup_printf("\"seed\":%s", s->seed ? "true" : "false"));
    g_ptr_array_add(out, g_strdup_printf("\"seed_ratio\":%s", ratio));
    g_ptr_array_add(out, g_strdup_printf("\"seed_minutes\":%d", s->seedMinutes));
    g_ptr_array_add(out, g_strdup_printf("\"dht\":%s", s->dht ? "true" : "false"));
    g_ptr_array_add(out, g_strdup_printf("\"upnp\":%s", s->upnp ? "true" : "false"));
    g_ptr_array_add(out, g_strdup_printf("\"encryption\":\"%s\"", s->encryption));
    g_ptr_array_add(out, g_strdup_printf("\"games\":\"%s\"", s->games));
    g_ptr_array_add(out, g_strdup_printf("\"notify\":%s", s->notify ? "true" : "false"));
    if (s->peerPort || s->portReset)
        g_ptr_array_add(out, g_strdup_printf("\"peer_port\":%d", s->peerPort));
    if (s->folder[0]) {
        size_t size = strlen(s->folder) * 6 + 3;
        char* q = g_malloc(size);
        ps5torrent_json_string(q, size, s->folder);
        g_ptr_array_add(out, g_strdup_printf("\"save_path\":%s", q));
        g_free(q);
    }
    g_ptr_array_add(out, NULL);
    return (char**)g_ptr_array_free(out, FALSE);
}

/* The daemon's /api/settings body for s. */
static char* daemonSettingsJSON(const Settings* s)
{
    char** pieces = daemonSettingsPieces(s);
    char* joined = g_strjoinv(",", pieces);
    char* out = g_strdup_printf("{%s}", joined);
    g_free(joined);
    g_strfreev(pieces);
    return out;
}

/* Ports the peer port mustn't take: ours and the other homebrew's
 * (TORRENT-PLAN.md, "Ports"). */
static gboolean portTaken(int port)
{
    static const int taken[] = { 2121, 8097, 9021, 9031, 9040, 9999, 10101, 52370, 52371, 52372, 52373 };
    for (unsigned i = 0; i < G_N_ELEMENTS(taken); i++)
        if (port == taken[i])
            return TRUE;
    return port >= 9041 && port <= 9049;
}

/* ---------------------------------------------------------------- the list */

static void torrentFree(gpointer data)
{
    PS5WKTorrent* t = data;
    g_free(t->id);
    g_free(t->name);
    g_free(t->state);
    g_free(t->savePath);
    g_free(t->path);
    g_free(t->error);
    g_free(t);
}

static char* dupString(const MJ* o, const char* key)
{
    const char* s = mj_string(o, key);
    return g_strdup(s ? s : "");
}

static gint newestFirst(gconstpointer a, gconstpointer b)
{
    const PS5WKTorrent* x = *(PS5WKTorrent* const*)a;
    const PS5WKTorrent* y = *(PS5WKTorrent* const*)b;
    if (x->added != y->added)
        return x->added > y->added ? -1 : 1;
    return strcmp(x->id, y->id);
}

/* The daemon's ids: 40 or 64 hex digits (they go into JSON and paths unescaped). */
static gboolean goodId(const char* id)
{
    size_t n = id ? strlen(id) : 0;
    if (n != 40 && n != 64)
        return FALSE;
    for (size_t i = 0; i < n; i++)
        if (!g_ascii_isxdigit(id[i]))
            return FALSE;
    return TRUE;
}

/* A number from the daemon (or torrents.json, which anyone can edit): finite, in range. */
static double sane(double v, double low, double high)
{
    return __builtin_isfinite(v) ? CLAMP(v, low, high) : low;
}

/* An array of /api/torrents rows (torrents.json has the same). */
static GPtrArray* parseList(const MJ* array)
{
    GPtrArray* out = g_ptr_array_new_with_free_func(torrentFree);
    for (unsigned i = 0; i < mj_length(array); i++) {
        const MJ* o = mj_at(array, i);
        if (!goodId(mj_string(o, "id")))
            continue;
        PS5WKTorrent* t = g_new0(PS5WKTorrent, 1);
        t->id = dupString(o, "id");
        t->name = dupString(o, "name");
        t->state = dupString(o, "state");
        t->progress = CLAMP(mj_number(o, "progress", 0), 0, 1);
        t->size = (gint64)mj_number(o, "size", 0);
        t->done = (gint64)mj_number(o, "done", 0);
        t->down = sane(mj_number(o, "down_rate", 0), 0, 1e12);
        t->up = sane(mj_number(o, "up_rate", 0), 0, 1e12);
        t->peers = (int)mj_number(o, "peers", 0);
        t->seeds = (int)mj_number(o, "seeds", 0);
        t->eta = sane(mj_number(o, "eta", -1), -1, 1e9);
        t->savePath = dupString(o, "save_path");
        t->path = dupString(o, "path");
        t->files = (int)mj_number(o, "files", 0);
        t->error = dupString(o, "error");
        t->ratio = mj_number(o, "ratio", 0);
        t->uploaded = (gint64)mj_number(o, "uploaded", 0);
        t->downloaded = (gint64)mj_number(o, "downloaded", 0);
        t->added = (gint64)mj_number(o, "added", 0);
        t->completed = (gint64)mj_number(o, "completed", 0);
        g_ptr_array_add(out, t);
    }
    g_ptr_array_sort(out, newestFirst);
    return out;
}

gboolean ps5wk_torrent_busy(const PS5WKTorrent* t)
{
    return t && (!strcmp(t->state, "downloading") || !strcmp(t->state, "metadata") || !strcmp(t->state, "checking")
        || (!strcmp(t->state, "queued") && t->progress < 1));
}

gboolean ps5wk_torrent_complete(const PS5WKTorrent* t)
{
    return t && (t->progress >= 1 || !strcmp(t->state, "seeding") || !strcmp(t->state, "finished"));
}

/* Something for the daemon to do: what it stays up for (its hasWork). */
static gboolean hasWork(const MJ* array)
{
    for (unsigned i = 0; i < mj_length(array); i++) {
        const char* state = mj_string(mj_at(array, i), "state");
        if (state && strcmp(state, "paused") && strcmp(state, "finished") && strcmp(state, "error"))
            return TRUE;
    }
    return FALSE;
}

typedef struct {
    GPtrArray* list;
    gboolean running;
} Snapshot;

static gboolean snapshotOnMain(gpointer data)
{
    Snapshot* s = data;
    if (!s->running) {
        /* torrents.json: the rates from when it last ran */
        for (unsigned i = 0; i < s->list->len; i++) {
            PS5WKTorrent* t = g_ptr_array_index(s->list, i);
            t->down = t->up = 0;
            t->eta = -1;
        }
    }
    if (torrents)
        g_ptr_array_unref(torrents);
    torrents = s->list;
    if (running != s->running)
        spike_log("[torrents] the torrent service is %s (%u torrent%s)", s->running ? "running" : "not running", torrents->len,
            torrents->len == 1 ? "" : "s");
    running = s->running;
    g_free(s);
    if (onChanged)
        onChanged();
    return G_SOURCE_REMOVE;
}

static gboolean changedOnMain(gpointer data)
{
    (void)data;
    if (onChanged)
        onChanged();
    return G_SOURCE_REMOVE;
}

/* ---------------------------------------------------------------- talking to it (the worker) */

static unsigned connects;     /* each time conn was connected anew */
static unsigned syncedConnects; /* the settings were compared on that connection */

static int connectDaemon(PS5TorrentConn* conn, char* why, size_t whySize)
{
    int r = ps5torrent_connect(conn, PS5TORRENT_DIR, 2000, why, whySize);
    if (!r)
        connects++;
    return r;
}

/* /api/status, for the settings. */
static void readStatus(PS5TorrentConn* conn)
{
    char* body = NULL;
    char why[128];
    int status = ps5torrent_request(conn, "GET", "/api/status", NULL, 3000, &body, why, sizeof why);
    MJ* j = status == 200 && body ? mj_parse(body) : NULL;
    g_mutex_lock(&settingsLock);
    service.known = j != NULL;
    if (j) {
        service.apiPort = (int)mj_number(j, "api_port", conn->port);
        service.peerPort = (int)mj_number(j, "peer_port", 0);
        service.dhtNodes = (int)mj_number(j, "dht_nodes", 0);
        snprintf(service.version, sizeof service.version, "%s", mj_string(j, "version") ? mj_string(j, "version") : "");
        snprintf(service.game, sizeof service.game, "%s", mj_string(j, "game") ? mj_string(j, "game") : "");
        const MJ* lan = mj_get(j, "lan");
        service.lan = lan && mj_bool(lan, "listening") && !mj_bool(lan, "off");
        service.lanPin = lan && mj_bool(lan, "pin");
    }
    service.at = g_get_monotonic_time();
    g_mutex_unlock(&settingsLock);
    mj_free(j);
    free(body);
}

static gint64 pushRetryAt; /* the worker's: a push the service couldn't take, again after this */

/* Settings changed here: to the daemon. */
static void pushSettings(PS5TorrentConn* conn)
{
    guint serial = 0;
    Settings s = currentSettings(&serial);
    if (!conn->port || !s.pending)
        return;
    if (g_get_monotonic_time() < pushRetryAt)
        return;
    char* json = daemonSettingsJSON(&s);
    char* body = NULL;
    char why[128] = "";
    int status = ps5torrent_request(conn, "POST", "/api/settings", json, 5000, &body, why, sizeof why);
    if (status == 400) {
        /* One bad value (an ini edited by hand) refuses them all: one at a
         * time, so only that one stays as the service has it (the adopt
         * takes it back). */
        spike_log("[torrents] the settings weren't taken: %s: one at a time", body ? body : "");
        char** pieces = daemonSettingsPieces(&s);
        for (char** p = pieces; *p; p++) {
            char* one = g_strdup_printf("{%s}", *p);
            char* reply = NULL;
            int code = ps5torrent_request(conn, "POST", "/api/settings", one, 5000, &reply, why, sizeof why);
            if (code != 200)
                spike_log("[torrents] refused by the torrent service: %s: %d %s", *p, code, reply ? reply : why);
            free(reply);
            g_free(one);
        }
        g_strfreev(pieces);
    }
    if (status < 0 || status >= 500) {
        /* not taken now (it couldn't write settings.json, or is ending):
         * still pending, sent again in a while */
        pushRetryAt = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    } else {
        /* taken, or refused (a refusal isn't sent again: it wouldn't
         * change); not pending any more unless they changed again meanwhile */
        g_mutex_lock(&settingsLock);
        if (settingsSerial == serial) {
            settings.pending = FALSE;
            settings.portReset = FALSE;
        }
        g_mutex_unlock(&settingsLock);
        saveSettings();
        syncedConnects = connects;
    }
    if (status != 200)
        spike_log("[torrents] the settings weren't taken: %d %s", status, status < 0 ? why : body ? body : "");
    else
        spike_log("[torrents] settings sent to the torrent service");
    free(body);
    g_free(json);
    if (status == 200)
        readStatus(conn);
}

/* Nothing pending here: the daemon's settings (its LAN page may have
 * changed them) become the browser's. */
static void adoptSettings(PS5TorrentConn* conn)
{
    char* body = NULL;
    char why[128] = "";
    int status = ps5torrent_request(conn, "GET", "/api/settings", NULL, 3000, &body, why, sizeof why);
    MJ* j = status == 200 && body ? mj_parse(body) : NULL;
    free(body);
    if (!j)
        return;
    syncedConnects = connects;
    g_mutex_lock(&settingsLock);
    gboolean changed = FALSE;
    if (!settings.pending) {
        Settings s = settings;
        s.downKiB = (int)((mj_number(j, "download_limit", s.downKiB * 1024.0) + 512) / 1024);
        s.upKiB = (int)((mj_number(j, "upload_limit", s.upKiB * 1024.0) + 512) / 1024);
        const MJ* v;
        if ((v = mj_get(j, "seed")) && mj_kind(v) == MJ_BOOL)
            s.seed = mj_bool(j, "seed");
        s.seedRatio = CLAMP(mj_number(j, "seed_ratio", s.seedRatio), 0, 1000);
        s.seedMinutes = (int)CLAMP(mj_number(j, "seed_minutes", s.seedMinutes), 0, 60 * 24 * 365);
        if ((v = mj_get(j, "dht")) && mj_kind(v) == MJ_BOOL)
            s.dht = mj_bool(j, "dht");
        if ((v = mj_get(j, "upnp")) && mj_kind(v) == MJ_BOOL)
            s.upnp = mj_bool(j, "upnp");
        const char* enc = mj_string(j, "encryption");
        if (enc && (!strcmp(enc, "enabled") || !strcmp(enc, "forced") || !strcmp(enc, "disabled")))
            snprintf(s.encryption, sizeof s.encryption, "%s", enc);
        const char* games = mj_string(j, "games");
        if (games && (!strcmp(games, "slow") || !strcmp(games, "pause") || !strcmp(games, "on")))
            snprintf(s.games, sizeof s.games, "%s", games);
        if ((v = mj_get(j, "notify")) && mj_kind(v) == MJ_BOOL)
            s.notify = mj_bool(j, "notify");
        char* a = daemonSettingsJSON(&s);
        char* b = daemonSettingsJSON(&settings);
        changed = strcmp(a, b) != 0;
        g_free(a);
        g_free(b);
        if (changed) {
            settings = s;
            settingsSerial++;
        }
        const char* savePath = mj_string(j, "save_path");
        int peerPort = (int)mj_number(j, "peer_port", 0);
        if ((settings.folder[0] && savePath && strcmp(savePath, settings.folder))
            || (settings.peerPort && peerPort && peerPort != settings.peerPort)) {
            /* where torrents added from its LAN page go (the browser's
             * folder), and a port set here (its settings.json lost): ours */
            settings.pending = TRUE;
            settingsSerial++;
        }
    }
    g_mutex_unlock(&settingsLock);
    mj_free(j);
    if (changed) {
        spike_log("[torrents] settings taken from the torrent service (changed there)");
        saveSettings();
        g_idle_add(changedOnMain, NULL);
    }
}

/* What to do about the settings on this connection: send ours, or take its. */
static void syncSettings(PS5TorrentConn* conn, gboolean look)
{
    if (!conn->port)
        return;
    if (currentSettings(NULL).pending)
        pushSettings(conn);
    else if (look || syncedConnects != connects)
        adoptSettings(conn);
}

/* ---------------------------------------------------------------- starting the daemon (the worker) */

static void daemonOutput(const char* line, gpointer data)
{
    (void)data;
    g_mutex_lock(&lastLineLock);
    snprintf(lastLine, sizeof lastLine, "%s", line);
    g_mutex_unlock(&lastLineLock);
}

static void daemonEnded(gboolean started, gpointer data)
{
    (void)data;
    g_atomic_int_set(&launched, 0);
    if (!started) {
        g_mutex_lock(&lastLineLock);
        snprintf(lastLine, sizeof lastLine, "elfldr didn't start it");
        g_mutex_unlock(&lastLineLock);
    }
    g_idle_add(changedOnMain, NULL);
}

/* Sends the ELF (unless a copy this title sent is still coming up) and
 * waits until it answers. */
static gboolean startDaemon(PS5TorrentConn* conn, char* why, size_t whySize)
{
    int elf = open(PS5TORRENT_ELF, O_RDONLY); /* not access(): see ps5torrent_port_file */
    if (elf >= 0)
        close(elf);
    if (elf < 0) {
        snprintf(why, whySize, "The torrent service isn't in this build of the browser");
        return FALSE;
    }
    WPEProcessManager* manager = wpe_process_manager_get_default();
    if (!manager) {
        snprintf(why, whySize, "The torrent service can't be started");
        return FALSE;
    }
    g_atomic_int_set(&starting, 1);
    g_idle_add(changedOnMain, NULL);
    if (g_atomic_int_compare_and_exchange(&launched, 0, 1)) {
        g_mutex_lock(&lastLineLock);
        lastLine[0] = 0;
        g_mutex_unlock(&lastLineLock);
        if (!wpe_process_manager_ps5_run_task_elf(manager, PS5TORRENT_ELF, "torrent", "start", daemonOutput, daemonEnded, NULL)) {
            g_atomic_int_set(&launched, 0);
            g_atomic_int_set(&starting, 0);
            snprintf(why, whySize, "The torrent service couldn't be started (the browser is closing)");
            return FALSE;
        }
        spike_log("[torrents] starting the torrent service (%s)", PS5TORRENT_ELF);
    }
    gint64 t0 = g_get_monotonic_time();
    gboolean up = FALSE;
    while (!up && g_get_monotonic_time() - t0 < START_WAIT_S * G_USEC_PER_SEC) {
        g_usleep(250 * 1000);
        if (ps5torrent_port_file(PS5TORRENT_DIR) && !connectDaemon(conn, why, whySize))
            up = TRUE;
        else if (!g_atomic_int_get(&launched))
            break; /* it ended: another copy kept the lock, or it failed */
    }
    g_atomic_int_set(&starting, 0);
    g_idle_add(changedOnMain, NULL);
    if (up) {
        spike_log("[torrents] the torrent service answers on port %d (%.1f s)", conn->port, (g_get_monotonic_time() - t0) / 1e6);
        return TRUE;
    }
    g_mutex_lock(&lastLineLock);
    snprintf(why, whySize, "The torrent service didn't start%s%s", *lastLine ? ": " : "", lastLine);
    g_mutex_unlock(&lastLineLock);
    spike_log("[torrents] %s", why);
    return FALSE;
}

/* ---------------------------------------------------------------- the worker */

static gboolean resultOnMain(gpointer data)
{
    Command* c = data;
    if (c->done) {
        MJ* j = c->reply ? mj_parse(c->reply) : NULL;
        if (c->status == 200) /* sent again after no answer: the first one added it */
            c->done(NULL, mj_string(j, "id"), mj_bool(j, "existing") && !c->maybeDone, c->user);
        else {
            const char* error = mj_string(j, "error");
            char text[300];
            if (error && *error)
                snprintf(text, sizeof text, "%s", error);
            else
                snprintf(text, sizeof text, "%s", c->why && *c->why ? c->why : "The torrent service didn't answer");
            if (text[0])
                text[0] = g_ascii_toupper(text[0]);
            c->done(text, NULL, FALSE, c->user);
        }
        mj_free(j);
    }
    g_free(c->method);
    g_free(c->path);
    g_free(c->body);
    g_free(c->reply);
    g_free(c->why);
    g_free(c);
    return G_SOURCE_REMOVE;
}

static void runCommand(PS5TorrentConn* conn, Command* c)
{
    char why[256] = "";
    char* body = NULL;
    int status = -1;
    if (c->start && !currentSettings(NULL).enabled) {
        snprintf(why, sizeof why, "Torrents are off (Settings, Downloads)");
        c->status = -1;
        c->why = g_strdup(why);
        g_idle_add(resultOnMain, c);
        return;
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!conn->port && connectDaemon(conn, why, sizeof why) != 0) {
            if (!c->start) {
                snprintf(why, sizeof why, "The torrent service isn't running");
                break;
            }
            if (!startDaemon(conn, why, sizeof why))
                break;
        }
        if (currentSettings(NULL).pending)
            pushSettings(conn);
        status = ps5torrent_request(conn, c->method, c->path, c->body, 20000, &body, why, sizeof why);
        if (status < 0) {
            conn->port = 0; /* it may have just ended: connected (or started) again */
            c->maybeDone = c->maybeDone || strcmp(c->method, "GET");
            continue;
        }
        if (c->maybeDone && status == 404 && g_str_has_suffix(c->path, "/remove")) {
            /* sent again after no answer: the first one removed it */
            g_clear_pointer(&body, free);
            body = strdup("{\"ok\":true}");
            status = 200;
        }
        if (status == 503 && c->start) {
            /* ending: once it's gone, a new copy */
            spike_log("[torrents] the torrent service is ending: %s waits for a new one", c->path);
            for (int i = 0; i < GONE_WAIT_S * 4 && ps5torrent_port_file(PS5TORRENT_DIR); i++)
                g_usleep(250 * 1000);
            conn->port = 0;
            g_clear_pointer(&body, free);
            status = -1;
            snprintf(why, sizeof why, "The torrent service was ending");
            continue;
        }
        break;
    }
    if (status != 200)
        spike_log("[torrents] %s %s: %d %s", c->method, c->path, status, status < 0 ? why : body ? body : "");
    c->status = status;
    c->reply = body ? g_strdup(body) : NULL;
    c->why = g_strdup(why);
    free(body);
    g_idle_add(resultOnMain, c);
}

static gpointer workerMain(gpointer data)
{
    (void)data;
    PS5TorrentConn conn;
    memset(&conn, 0, sizeof conn);
    char* lastBody = NULL;
    gboolean lastRunning = FALSE, firstLook = TRUE, anyBusy = FALSE;
    gint64 fileStamp = -1; /* torrents.json's mtime and size, read last */
    gint64 nextPoll = g_get_monotonic_time() + FIRST_LOOK_S * G_USEC_PER_SEC;
    for (;;) {
        gint64 now = g_get_monotonic_time();
        Command* c = g_async_queue_timeout_pop(queue, (guint64)MAX(0, nextPoll - now));
        if (c == &pollNow)
            g_atomic_int_set(&pollQueued, 0);
        else if (c)
            runCommand(&conn, c);
        /* the list */
        char* body = NULL;
        gboolean up = FALSE;
        if (!conn.port && ps5torrent_port_file(PS5TORRENT_DIR)) {
            char why[128];
            connectDaemon(&conn, why, sizeof why);
        }
        if (g_atomic_int_compare_and_exchange(&lookAgain, 1, 0))
            firstLook = TRUE;
        if (conn.port) {
            gboolean look = g_atomic_int_compare_and_exchange(&wantStatus, 1, 0);
            gboolean fresh = syncedConnects != connects;
            syncSettings(&conn, look);
            if (look || fresh)
                readStatus(&conn);
        }
        if (conn.port) {
            char why[128];
            int status = ps5torrent_request(&conn, "GET", "/api/torrents", NULL, 5000, &body, why, sizeof why);
            up = status == 200;
            if (!up) {
                conn.port = 0;
                g_clear_pointer(&body, free);
            }
        }
        if (!up) {
            g_mutex_lock(&settingsLock);
            service.known = FALSE;
            g_mutex_unlock(&settingsLock);
            /* not running: what it left in torrents.json, read again when it changes */
            struct stat st;
            gint64 stamp = stat(PS5TORRENT_DIR "/torrents.json", &st) == 0 ? (gint64)st.st_mtime * 1000003 + st.st_size : 0;
            if (lastRunning || stamp != fileStamp) {
                fileStamp = stamp;
                char* text = NULL;
                if (stamp && g_file_get_contents(PS5TORRENT_DIR "/torrents.json", &text, NULL, NULL))
                    body = strdup(text);
                g_free(text);
            } else if (lastBody)
                body = strdup(lastBody);
        }
        MJ* j = body ? mj_parse(body) : NULL;
        const MJ* array = mj_get(j, "torrents");
        if (firstLook) {
            firstLook = FALSE;
            if (!up && array && hasWork(array) && ps5wk_torrents_enabled()) {
                spike_log("[torrents] torrents from before with work left (downloading or seeding): starting the torrent service");
                char why[256];
                if (startDaemon(&conn, why, sizeof why)) {
                    g_clear_pointer(&body, free);
                    mj_free(j);
                    j = NULL;
                    nextPoll = 0;
                    continue;
                }
            }
        }
        anyBusy = FALSE;
        for (unsigned i = 0; i < mj_length(array); i++) {
            const char* state = mj_string(mj_at(array, i), "state");
            anyBusy = anyBusy || (state && (!strcmp(state, "downloading") || !strcmp(state, "metadata") || !strcmp(state, "checking")));
        }
        const char* text = body ? body : "";
        if (up != lastRunning || !lastBody || strcmp(text, lastBody)) {
            /* torrents.json has "running" and "written" around the same rows */
            Snapshot* s = g_new0(Snapshot, 1);
            s->list = parseList(array);
            s->running = up;
            g_idle_add(snapshotOnMain, s);
            free(lastBody);
            lastBody = strdup(text);
            lastRunning = up;
        }
        mj_free(j);
        free(body);
        /* every second while something downloads or the list is drawn (the
         * rates), else 5 s; not running: 15 s (a stat) */
        gboolean drawn = g_get_monotonic_time() - (gint64)(gintptr)g_atomic_pointer_get(&drawnAt) < 3 * G_USEC_PER_SEC;
        nextPoll = g_get_monotonic_time() + (up ? (anyBusy || drawn ? 1 : 5) : drawn ? 3 : 15) * G_USEC_PER_SEC;
    }
    return NULL;
}

static void ensureWorker(void)
{
    if (worker)
        return;
    queue = g_async_queue_new();
    worker = g_thread_new("ps5-torrents", workerMain, NULL);
}

static void queueCommand(const char* method, const char* path, char* body, gboolean start, PS5WKTorrentDone done, gpointer user)
{
    ensureWorker();
    Command* c = g_new0(Command, 1);
    c->method = g_strdup(method);
    c->path = g_strdup(path);
    c->body = body; /* taken */
    c->start = start;
    c->done = done;
    c->user = user;
    g_async_queue_push(queue, c);
}

/* ---------------------------------------------------------------- the API */

void ps5wk_torrents_init(void (*changed)(void))
{
    onChanged = changed;
    torrents = g_ptr_array_new_with_free_func(torrentFree);
    /* Only someone who has had torrents gets the worker now; the first add
     * starts it otherwise. */
    struct stat st;
    if (stat(PS5TORRENT_DIR "/torrents.json", &st) == 0 || stat(PS5TORRENT_DIR "/port", &st) == 0)
        ensureWorker();
}

gboolean ps5wk_torrents_enabled(void)
{
    return currentSettings(NULL).enabled;
}

static gboolean boolText(const char* v, gboolean* out)
{
    if (!strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "on")) {
        *out = TRUE;
        return TRUE;
    }
    if (!strcmp(v, "0") || !strcmp(v, "false") || !strcmp(v, "off")) {
        *out = FALSE;
        return TRUE;
    }
    return FALSE;
}

static gboolean wholeText(const char* v, long lo, long hi, int* out)
{
    char* end = NULL;
    long n = strtol(v, &end, 10);
    if (!*v || *end || n < lo || n > hi)
        return FALSE;
    *out = (int)n;
    return TRUE;
}

static void quitDone(const char* error, const char* id, gboolean existing, gpointer user)
{
    (void)id;
    (void)existing;
    (void)user;
    spike_log("[torrents] the torrent service %s", error ? error : "was asked to end");
}

const char* ps5wk_torrents_set(GHashTable* params)
{
    guint serial = 0;
again:;
    Settings s = currentSettings(&serial), was = s;
    static const char* const keys[] = { "enabled", "keepRunning", "downloadLimit", "uploadLimit", "seed", "seedRatio", "seedMinutes", "dht", "upnp",
        "encryption", "games", "notify", "peerPort" };
    gboolean any = FALSE;
    for (unsigned i = 0; i < G_N_ELEMENTS(keys); i++) {
        const char* v = g_hash_table_lookup(params, keys[i]);
        if (!v)
            continue;
        any = TRUE;
        const char* k = keys[i];
        if (!strcmp(k, "enabled") ? !boolText(v, &s.enabled)
                : !strcmp(k, "keepRunning") ? !boolText(v, &s.keepRunning)
                : !strcmp(k, "seed") ? !boolText(v, &s.seed)
                : !strcmp(k, "dht") ? !boolText(v, &s.dht)
                : !strcmp(k, "upnp") ? !boolText(v, &s.upnp)
                : !strcmp(k, "notify") ? !boolText(v, &s.notify)
                : FALSE)
            return "On (1) or off (0)";
        if (!strcmp(k, "downloadLimit") && !wholeText(v, 0, 1024 * 1024, &s.downKiB))
            return "A speed limit is a whole number of KiB/s (0: none)";
        if (!strcmp(k, "uploadLimit") && !wholeText(v, 0, 1024 * 1024, &s.upKiB))
            return "A speed limit is a whole number of KiB/s (0: none)";
        if (!strcmp(k, "seedMinutes") && !wholeText(v, 0, 60 * 24 * 365, &s.seedMinutes))
            return "Minutes, 0 for no limit";
        if (!strcmp(k, "seedRatio")) {
            char* end = NULL;
            double r = g_ascii_strtod(v, &end);
            if (!*v || *end || !(r >= 0 && r <= 1000))
                return "A ratio from 0 (no limit) to 1000";
            s.seedRatio = r;
        }
        if (!strcmp(k, "encryption")) {
            if (strcmp(v, "enabled") && strcmp(v, "forced") && strcmp(v, "disabled"))
                return "encryption=enabled|forced|disabled";
            snprintf(s.encryption, sizeof s.encryption, "%s", v);
        }
        if (!strcmp(k, "games")) {
            if (strcmp(v, "slow") && strcmp(v, "pause") && strcmp(v, "on"))
                return "games=slow|pause|on";
            snprintf(s.games, sizeof s.games, "%s", v);
        }
        if (!strcmp(k, "peerPort")) {
            if (!wholeText(v, 0, 65535, &s.peerPort) || (s.peerPort && s.peerPort < 1025))
                return "A port from 1025 to 65535 (0: one picked at random)";
            if (portTaken(s.peerPort))
                return "Another program on the PS5 uses that port: choose another";
            if (!s.peerPort && was.peerPort)
                s.portReset = TRUE;
        }
    }
    if (!any)
        return "Nothing to change";
    char* a = daemonSettingsJSON(&s);
    char* b = daemonSettingsJSON(&was);
    if (strcmp(a, b))
        s.pending = TRUE; /* for the daemon: sent when it next answers */
    g_free(a);
    g_free(b);
    g_mutex_lock(&settingsLock);
    if (settingsSerial != serial) {
        /* the worker took the daemon's meanwhile: on top of those */
        g_mutex_unlock(&settingsLock);
        goto again;
    }
    settings = s;
    settingsSerial++;
    g_mutex_unlock(&settingsLock);
    saveSettings();
    spike_log("[torrents] settings: on %d, keep running %d, limits %d/%d KiB/s, seed %d (ratio %.2f, %d min), DHT %d, UPnP %d, encryption %s, games %s, notify %d, peer port %d",
        s.enabled, s.keepRunning, s.downKiB, s.upKiB, s.seed, s.seedRatio, s.seedMinutes, s.dht, s.upnp, s.encryption, s.games, s.notify, s.peerPort);
    if (was.enabled && !s.enabled) {
        /* off: the daemon ends (its torrents carry on when they are on again) */
        while (ps5wk_torrents_ask_count())
            ps5wk_torrents_ask_drop(ps5wk_torrents_ask_at(0)->id);
        if (running || g_atomic_int_get(&launched))
            queueCommand("POST", "/api/quit", NULL, FALSE, quitDone, NULL);
    } else if (!was.enabled && s.enabled) {
        g_atomic_int_set(&lookAgain, 1);
    }
    if (worker)
        wakeWorker(); /* sent now */
    if (onChanged)
        onChanged();
    return NULL;
}

/* For JSON: a string's characters escaped. */
static void appendString(GString* out, const char* value)
{
    size_t size = strlen(value) * 6 + 3;
    char* q = g_malloc(size);
    ps5torrent_json_string(q, size, value);
    g_string_append(out, q);
    g_free(q);
}

char* ps5wk_torrents_settings_json(void)
{
    Settings s = currentSettings(NULL);
    char ratio[32];
    g_ascii_formatd(ratio, sizeof ratio, "%.2f", s.seedRatio);
    GString* out = g_string_new(NULL);
    g_string_append_printf(out,
        "{\"enabled\":%s,\"keepRunning\":%s,\"downloadLimit\":%d,\"uploadLimit\":%d,\"seed\":%s,\"seedRatio\":%s,\"seedMinutes\":%d,\"dht\":%s,"
        "\"upnp\":%s,\"encryption\":\"%s\",\"games\":\"%s\",\"notify\":%s,\"peerPort\":%d",
        s.enabled ? "true" : "false", s.keepRunning ? "true" : "false", s.downKiB, s.upKiB, s.seed ? "true" : "false", ratio, s.seedMinutes,
        s.dht ? "true" : "false", s.upnp ? "true" : "false", s.encryption, s.games, s.notify ? "true" : "false", s.peerPort);
    int elf = open(PS5TORRENT_ELF, O_RDONLY);
    if (elf >= 0)
        close(elf);
    g_mutex_lock(&settingsLock);
    g_string_append_printf(out, ",\"service\":{\"inBuild\":%s,\"running\":%s,\"starting\":%s", elf >= 0 ? "true" : "false",
        service.known ? "true" : "false", g_atomic_int_get(&starting) ? "true" : "false");
    if (service.known) {
        g_string_append_printf(out, ",\"apiPort\":%d,\"peerPort\":%d,\"dhtNodes\":%d,\"version\":", service.apiPort, service.peerPort, service.dhtNodes);
        appendString(out, service.version);
        g_string_append_printf(out, ",\"lan\":%s,\"lanPin\":%s", service.lan ? "true" : "false", service.lanPin ? "true" : "false");
        g_string_append(out, ",\"game\":");
        if (*service.game)
            appendString(out, service.game);
        else
            g_string_append(out, "null");
    }
    gboolean stale = g_get_monotonic_time() - service.at > 5 * G_USEC_PER_SEC;
    g_mutex_unlock(&settingsLock);
    g_string_append(out, "}}");
    if (stale && worker) {
        /* shown: fresh numbers for the next look */
        g_atomic_int_set(&wantStatus, 1);
        wakeWorker();
    }
    return g_string_free(out, FALSE);
}

void ps5wk_torrents_wind_down(void)
{
    Settings s = currentSettings(NULL);
    if (s.keepRunning && s.enabled)
        return;
    if (!ps5torrent_port_file(PS5TORRENT_DIR))
        return;
    /* here, not on the worker: the title is ending */
    PS5TorrentConn conn;
    char why[128] = "";
    char* body = NULL;
    int status = -1;
    if (!ps5torrent_connect(&conn, PS5TORRENT_DIR, 1000, why, sizeof why))
        status = ps5torrent_request(&conn, "POST", "/api/quit", NULL, 1500, &body, why, sizeof why);
    spike_log("[torrents] wind-down: %s", status == 200 ? "the torrent service was asked to end (keep running is off)"
        : status < 0 ? why : "the torrent service refused to end");
    free(body);
}

void ps5wk_torrents_set_folder(const char* dir)
{
    if (!dir || strlen(dir) >= sizeof settings.folder)
        return;
    currentSettings(NULL); /* loaded */
    g_mutex_lock(&settingsLock);
    gboolean changed = strcmp(settings.folder, dir) != 0, first = !settings.folder[0];
    if (changed) {
        snprintf(settings.folder, sizeof settings.folder, "%s", dir);
        if (!first) {
            settings.pending = TRUE;
            settingsSerial++;
        }
    }
    g_mutex_unlock(&settingsLock);
    if (changed && !first && worker)
        wakeWorker();
}

gboolean ps5wk_torrents_is_magnet(const char* uri)
{
    return uri && !g_ascii_strncasecmp(uri, "magnet:", 7);
}

gboolean ps5wk_torrents_running(void)
{
    return running;
}

int ps5wk_torrents_lan_port(void)
{
    g_mutex_lock(&settingsLock);
    int port = running && service.known && service.lan ? service.apiPort : 0;
    g_mutex_unlock(&settingsLock);
    return port;
}

gboolean ps5wk_torrents_starting(void)
{
    return g_atomic_int_get(&starting) != 0;
}

unsigned ps5wk_torrents_count(void)
{
    return torrents ? torrents->len : 0;
}

void ps5wk_torrents_drawn(void)
{
    g_atomic_pointer_set(&drawnAt, (gpointer)(gintptr)g_get_monotonic_time());
}

const PS5WKTorrent* ps5wk_torrents_at(unsigned index)
{
    return torrents && index < torrents->len ? g_ptr_array_index(torrents, index) : NULL;
}

const PS5WKTorrent* ps5wk_torrents_find(const char* id)
{
    for (unsigned i = 0; id && torrents && i < torrents->len; i++) {
        PS5WKTorrent* t = g_ptr_array_index(torrents, i);
        if (!strcmp(t->id, id))
            return t;
    }
    return NULL;
}

void ps5wk_torrents_shown(void)
{
    g_atomic_pointer_set(&drawnAt, (gpointer)(gintptr)g_get_monotonic_time());
    if (worker)
        wakeWorker();
}

static char* bodyWith(const char* key, const char* value, const char* savePath)
{
    GString* s = g_string_new("{");
    char* q = g_malloc(strlen(value) * 6 + 3);
    ps5torrent_json_string(q, strlen(value) * 6 + 3, value);
    g_string_append_printf(s, "\"%s\":%s", key, q);
    g_free(q);
    if (savePath) {
        q = g_malloc(strlen(savePath) * 6 + 3);
        ps5torrent_json_string(q, strlen(savePath) * 6 + 3, savePath);
        g_string_append_printf(s, ",\"save_path\":%s", q);
        g_free(q);
    }
    g_string_append_c(s, '}');
    return g_string_free(s, FALSE);
}

void ps5wk_torrents_add_magnet(const char* magnet, const char* savePath, PS5WKTorrentDone done, gpointer user)
{
    spike_log("[torrents] adding a magnet link into %s", savePath ? savePath : "(the default folder)");
    queueCommand("POST", "/api/add", bodyWith("magnet", magnet, savePath), TRUE, done, user);
}

void ps5wk_torrents_add_file(const char* path, const char* savePath, PS5WKTorrentDone done, gpointer user)
{
    spike_log("[torrents] adding %s into %s", path, savePath ? savePath : "(the default folder)");
    queueCommand("POST", "/api/add", bodyWith("path", path, savePath), TRUE, done, user);
}

void ps5wk_torrents_action(const char* id, const char* action, gboolean deleteFiles, PS5WKTorrentDone done, gpointer user)
{
    char* path = g_strdup_printf("/api/torrent/%s/%s", id, action);
    gboolean remove = !strcmp(action, "remove");
    spike_log("[torrents] %s %s%s", action, id, remove && deleteFiles ? " (and its files)" : "");
    /* resume needs the daemon; the others act on a running one (a torrent
     * shown from torrents.json while it isn't running: started for that too) */
    queueCommand("POST", path, remove ? g_strdup(deleteFiles ? "{\"delete_files\":true}" : "{\"delete_files\":false}") : NULL, TRUE, done, user);
    g_free(path);
}

/* ---------------------------------------------------------------- magnet links waiting */

static void askFree(gpointer data)
{
    PS5WKTorrentAsk* a = data;
    g_free(a->magnet);
    g_free(a->name);
    g_free(a->hash);
    g_free(a->file);
    g_free(a->folder);
    g_free(a->sample);
    g_free(a->top);
    g_free(a);
}

/* ---- a .torrent's contents (bencode), for "Add this torrent?" */

typedef struct {
    const char* p;
    const char* end;
} BReader;

static gboolean bString(BReader* r, const char** s, gsize* n)
{
    const char* p = r->p;
    gsize length = 0;
    if (p >= r->end || !g_ascii_isdigit(*p))
        return FALSE;
    for (; p < r->end && g_ascii_isdigit(*p); p++) {
        length = length * 10 + (gsize)(*p - '0');
        if (length > (gsize)(r->end - r->p))
            return FALSE;
    }
    if (p >= r->end || *p != ':' || (gsize)(r->end - p - 1) < length)
        return FALSE;
    *s = p + 1;
    *n = length;
    r->p = p + 1 + length;
    return TRUE;
}

static gboolean bInt(BReader* r, gint64* v)
{
    if (r->p >= r->end || *r->p != 'i')
        return FALSE;
    char* stop = NULL;
    const char* e = memchr(r->p, 'e', (size_t)(r->end - r->p));
    if (!e || e - r->p > 24)
        return FALSE;
    char digits[32];
    memcpy(digits, r->p + 1, (size_t)(e - r->p - 1));
    digits[e - r->p - 1] = 0;
    *v = g_ascii_strtoll(digits, &stop, 10);
    if (!*digits || *stop)
        return FALSE;
    r->p = e + 1;
    return TRUE;
}

static gboolean bSkip(BReader* r, int depth)
{
    if (r->p >= r->end || depth > 64)
        return FALSE;
    char c = *r->p;
    if (c == 'i') {
        gint64 v;
        return bInt(r, &v);
    }
    if (c == 'l' || c == 'd') {
        r->p++;
        while (r->p < r->end && *r->p != 'e') {
            const char* k;
            gsize n;
            if ((c == 'd' && !bString(r, &k, &n)) || !bSkip(r, depth + 1))
                return FALSE;
        }
        if (r->p >= r->end)
            return FALSE;
        r->p++;
        return TRUE;
    }
    const char* s;
    gsize n;
    return bString(r, &s, &n);
}

/* The key's value in the dict at r (r left at the dict), or FALSE. */
static gboolean bFind(BReader dict, const char* key, BReader* value)
{
    if (dict.p >= dict.end || *dict.p != 'd')
        return FALSE;
    dict.p++;
    size_t keyLength = strlen(key);
    while (dict.p < dict.end && *dict.p != 'e') {
        const char* k;
        gsize n;
        if (!bString(&dict, &k, &n))
            return FALSE;
        BReader at = dict;
        if (!bSkip(&dict, 1))
            return FALSE;
        if (n == keyLength && !memcmp(k, key, n)) {
            *value = (BReader) { at.p, dict.p };
            return TRUE;
        }
    }
    return FALSE;
}

static char* bText(BReader r)
{
    const char* s;
    gsize n;
    if (!bString(&r, &s, &n))
        return NULL;
    char* t = g_strndup(s, n);
    if (!g_utf8_validate(t, -1, NULL)) {
        char* fixed = g_utf8_make_valid(t, -1);
        g_free(t);
        t = fixed;
    }
    return t;
}

typedef struct {
    gint64 size;
    int count;
    GPtrArray* first; /* the first three paths */
} BFiles;

static void noteFile(BFiles* f, const char* path, gint64 length)
{
    f->size += MAX(0, length);
    if (f->count++ < 3)
        g_ptr_array_add(f->first, g_strdup(path));
}

/* A v2 file tree: name -> { "": { length } } or name -> a tree. */
static void walkTree(BReader tree, const char* prefix, BFiles* f, int depth)
{
    if (tree.p >= tree.end || *tree.p != 'd' || depth > 32)
        return;
    tree.p++;
    while (tree.p < tree.end && *tree.p != 'e' && f->count < 100000) {
        const char* k;
        gsize n;
        if (!bString(&tree, &k, &n))
            return;
        BReader sub = tree;
        if (!bSkip(&tree, 1))
            return;
        sub.end = tree.p;
        if (!n) {
            BReader length;
            gint64 v = 0;
            if (bFind(sub, "length", &length))
                bInt(&length, &v);
            noteFile(f, prefix, v);
            continue;
        }
        char* name = g_strndup(k, n);
        char* path = *prefix ? g_strdup_printf("%s/%s", prefix, name) : g_strdup(name);
        walkTree(sub, path, f, depth + 1);
        g_free(path);
        g_free(name);
    }
}

unsigned ps5wk_torrents_ask_file(const char* path, const char* folder, unsigned download, gboolean* full)
{
    *full = FALSE;
    gchar* data = NULL;
    gsize length = 0;
    struct stat st;
    if (stat(path, &st) || st.st_size > 16 * 1024 * 1024 || !g_file_get_contents(path, &data, &length, NULL))
        return 0;
    BReader top = { data, data + length }, info, v;
    BReader whole = top;
    if (!bSkip(&whole, 0) || !bFind(top, "info", &info) || *info.p != 'd') {
        g_free(data);
        return 0;
    }
    /* the id the daemon gives it: the v1 hash, else the v2 one */
    gboolean v1 = bFind(info, "pieces", &v);
    char* hash = g_compute_checksum_for_data(v1 ? G_CHECKSUM_SHA1 : G_CHECKSUM_SHA256, (const guchar*)info.p, (gsize)(info.end - info.p));
    char* name = bFind(info, "name", &v) ? bText(v) : NULL;
    BFiles f = { 0, 0, g_ptr_array_new_with_free_func(g_free) };
    BReader list;
    gboolean known = TRUE;
    if (bFind(info, "files", &list) && *list.p == 'l') {
        list.p++;
        while (list.p < list.end && *list.p != 'e') {
            BReader entry = list, parts;
            if (!bSkip(&list, 1))
                break;
            entry.end = list.p;
            gint64 size = 0;
            if (bFind(entry, "length", &v))
                bInt(&v, &size);
            GString* p = g_string_new(name);
            if (bFind(entry, "path", &parts) && *parts.p == 'l') {
                parts.p++;
                while (parts.p < parts.end && *parts.p != 'e') {
                    BReader part = parts;
                    if (!bSkip(&parts, 2))
                        break;
                    char* t = bText(part);
                    g_string_append_printf(p, "/%s", t ? t : "?");
                    g_free(t);
                }
            }
            noteFile(&f, p->str, size);
            g_string_free(p, TRUE);
        }
    } else if (bFind(info, "length", &v)) {
        gint64 size = 0;
        bInt(&v, &size);
        noteFile(&f, name ? name : "?", size);
    } else if (bFind(info, "file tree", &v)) {
        walkTree(v, "", &f, 0);
        /* v2: one file at the top is that file, more are in a folder named name */
        for (unsigned i = 0; f.count > 1 && name && i < f.first->len; i++) {
            char* prefixed = g_strdup_printf("%s/%s", name, (char*)g_ptr_array_index(f.first, i));
            g_free(g_ptr_array_index(f.first, i));
            g_ptr_array_index(f.first, i) = prefixed;
        }
    } else
        known = FALSE;
    g_free(data);
    g_ptr_array_add(f.first, NULL);
    char* sample = g_strjoinv(", ", (char**)f.first->pdata);
    g_ptr_array_free(f.first, TRUE);
    if (!asks)
        asks = g_ptr_array_new_with_free_func(askFree);
    for (unsigned i = 0; i < asks->len; i++) {
        PS5WKTorrentAsk* a = g_ptr_array_index(asks, i);
        if (!strcmp(a->hash, hash)) {
            g_free(hash);
            g_free(name);
            g_free(sample);
            return a->id;
        }
    }
    if (asks->len >= ASKS_MAX) {
        *full = TRUE;
        g_free(hash);
        g_free(name);
        g_free(sample);
        return 0;
    }
    PS5WKTorrentAsk* a = g_new0(PS5WKTorrentAsk, 1);
    a->id = nextAsk++;
    a->hash = hash;
    a->name = name && *name ? name : g_strdup(hash);
    if (a->name != name)
        g_free(name);
    a->file = g_strdup(path);
    a->folder = g_strdup(folder);
    a->download = download;
    a->size = known ? f.size : -1;
    a->count = f.count;
    a->sample = sample;
    /* libtorrent's: a torrent of one file is that file, of more a folder */
    a->top = g_strdup(strcmp(a->name, hash) ? a->name : "");
    if (strchr(a->top, '/') || !strcmp(a->top, "..") || !strcmp(a->top, "."))
        a->top[0] = 0;
    g_ptr_array_add(asks, a);
    spike_log("[torrents] a .torrent to ask about: %s (%d files)", a->hash, a->count);
    return a->id;
}

/* A query parameter of the magnet link, decoded (g_free), or NULL. */
static char* magnetParam(const char* magnet, const char* key, const char* prefix)
{
    const char* q = strchr(magnet, '?');
    if (!q)
        return NULL;
    size_t keyLen = strlen(key);
    for (const char* p = q + 1; *p;) {
        const char* amp = strchr(p, '&');
        size_t n = amp ? (size_t)(amp - p) : strlen(p);
        if (n > keyLen && !strncmp(p, key, keyLen) && p[keyLen] == '=') {
            char* raw = g_strndup(p + keyLen + 1, n - keyLen - 1);
            for (char* c = raw; *c; c++)
                if (*c == '+')
                    *c = ' ';
            char* value = g_uri_unescape_string(raw, NULL);
            g_free(raw);
            if (value && (!prefix || !g_ascii_strncasecmp(value, prefix, strlen(prefix))))
                return value;
            g_free(value);
        }
        p += n + (amp ? 1 : 0);
    }
    return NULL;
}

/* An info hash the daemon can take: btih 40 hex digits or 32 base32,
 * btmh a SHA-256 multihash (1220 and 64 hex digits). */
static gboolean goodHash(const char* hash, gboolean v2)
{
    size_t n = strlen(hash);
    if (v2) {
        if (n != 68 || g_ascii_strncasecmp(hash, "1220", 4))
            return FALSE;
        for (size_t i = 4; i < n; i++)
            if (!g_ascii_isxdigit(hash[i]))
                return FALSE;
        return TRUE;
    }
    for (size_t i = 0; i < n; i++)
        if (n == 40 ? !g_ascii_isxdigit(hash[i]) : n == 32 ? !(g_ascii_isalpha(hash[i]) || (hash[i] >= '2' && hash[i] <= '7')) : TRUE)
            return FALSE;
    return n == 40 || n == 32;
}

unsigned ps5wk_torrents_ask(const char* given)
{
    /* As the daemon takes it: "magnet:?" in lower case, valid UTF-8. */
    if (!ps5wk_torrents_is_magnet(given) || given[7] != '?' || strlen(given) > 8192 || !g_utf8_validate(given, -1, NULL))
        return 0;
    char* magnet = g_strconcat("magnet:", given + 7, NULL);
    gboolean v2 = FALSE;
    char* xt = magnetParam(magnet, "xt", "urn:btih:");
    if (!xt) {
        xt = magnetParam(magnet, "xt", "urn:btmh:");
        v2 = TRUE;
    }
    if (!xt || !goodHash(xt + 9, v2)) {
        g_free(xt);
        g_free(magnet);
        return 0;
    }
    char* hash = g_ascii_strdown(xt + 9, -1);
    g_free(xt);
    if (!asks)
        asks = g_ptr_array_new_with_free_func(askFree);
    for (unsigned i = 0; i < asks->len; i++) {
        PS5WKTorrentAsk* a = g_ptr_array_index(asks, i);
        if (!strcmp(a->hash, hash)) {
            g_free(hash);
            g_free(magnet);
            return a->id;
        }
    }
    if (asks->len >= ASKS_MAX) {
        g_free(hash);
        g_free(magnet);
        return 0;
    }
    PS5WKTorrentAsk* a = g_new0(PS5WKTorrentAsk, 1);
    a->id = nextAsk++;
    a->magnet = magnet; /* taken */
    char* dn = magnetParam(magnet, "dn", NULL);
    if (dn && g_utf8_validate(dn, -1, NULL) && *dn) {
        if (strlen(dn) > 180) {
            char* end = g_utf8_find_prev_char(dn, dn + 180);
            if (end)
                *end = 0;
        }
        a->name = dn;
    } else {
        g_free(dn);
        a->name = g_strdup(hash);
    }
    a->hash = hash;
    a->size = -1;
    /* what it would make in the folder, if dn= is its name (a hint) */
    a->top = g_strdup(strcmp(a->name, hash) && !strchr(a->name, '/') && strcmp(a->name, "..") && strcmp(a->name, ".") ? a->name : "");
    g_ptr_array_add(asks, a);
    spike_log("[torrents] a magnet link to ask about: %s", a->hash);
    return a->id;
}

unsigned ps5wk_torrents_ask_count(void)
{
    return asks ? asks->len : 0;
}

const PS5WKTorrentAsk* ps5wk_torrents_ask_at(unsigned index)
{
    return asks && index < asks->len ? g_ptr_array_index(asks, index) : NULL;
}

const PS5WKTorrentAsk* ps5wk_torrents_ask_find(unsigned id)
{
    for (unsigned i = 0; asks && i < asks->len; i++) {
        PS5WKTorrentAsk* a = g_ptr_array_index(asks, i);
        if (a->id == id)
            return a;
    }
    return NULL;
}

void ps5wk_torrents_ask_drop(unsigned id)
{
    for (unsigned i = 0; asks && i < asks->len; i++) {
        if (((PS5WKTorrentAsk*)g_ptr_array_index(asks, i))->id == id) {
            g_ptr_array_remove_index(asks, i);
            return;
        }
    }
}
