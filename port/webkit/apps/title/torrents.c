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
} Command;

static void (*onChanged)(void);
static GAsyncQueue* queue;
static GThread* worker;
static Command pollNow; /* pushed to wake the worker for a poll */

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

/* An array of /api/torrents rows (torrents.json has the same). */
static GPtrArray* parseList(const MJ* array)
{
    GPtrArray* out = g_ptr_array_new_with_free_func(torrentFree);
    for (unsigned i = 0; i < mj_length(array); i++) {
        const MJ* o = mj_at(array, i);
        if (!mj_string(o, "id"))
            continue;
        PS5WKTorrent* t = g_new0(PS5WKTorrent, 1);
        t->id = dupString(o, "id");
        t->name = dupString(o, "name");
        t->state = dupString(o, "state");
        t->progress = CLAMP(mj_number(o, "progress", 0), 0, 1);
        t->size = (gint64)mj_number(o, "size", 0);
        t->done = (gint64)mj_number(o, "done", 0);
        t->down = mj_number(o, "down_rate", 0);
        t->up = mj_number(o, "up_rate", 0);
        t->peers = (int)mj_number(o, "peers", 0);
        t->seeds = (int)mj_number(o, "seeds", 0);
        t->eta = mj_number(o, "eta", -1);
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
        if (ps5torrent_port_file(PS5TORRENT_DIR) && !ps5torrent_connect(conn, PS5TORRENT_DIR, 2000, why, whySize))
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
        if (c->status == 200)
            c->done(NULL, mj_string(j, "id"), mj_bool(j, "existing"), c->user);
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
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!conn->port && ps5torrent_connect(conn, PS5TORRENT_DIR, 2000, why, sizeof why) != 0) {
            if (!c->start) {
                snprintf(why, sizeof why, "The torrent service isn't running");
                break;
            }
            if (!startDaemon(conn, why, sizeof why))
                break;
        }
        status = ps5torrent_request(conn, c->method, c->path, c->body, 20000, &body, why, sizeof why);
        if (status < 0) {
            conn->port = 0; /* it may have just ended: connected (or started) again */
            continue;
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
        if (c && c != &pollNow)
            runCommand(&conn, c);
        /* the list */
        char* body = NULL;
        gboolean up = FALSE;
        if (!conn.port && ps5torrent_port_file(PS5TORRENT_DIR)) {
            char why[128];
            ps5torrent_connect(&conn, PS5TORRENT_DIR, 2000, why, sizeof why);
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
                spike_log("[torrents] unfinished torrents from before: starting the torrent service");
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
    return TRUE; /* the setting comes with phase 3 (TORRENT-PLAN.md); on by default */
}

gboolean ps5wk_torrents_is_magnet(const char* uri)
{
    return uri && !g_ascii_strncasecmp(uri, "magnet:", 7);
}

gboolean ps5wk_torrents_running(void)
{
    return running;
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
        g_async_queue_push(queue, &pollNow);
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
    g_free(a);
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

unsigned ps5wk_torrents_ask(const char* magnet)
{
    if (!ps5wk_torrents_is_magnet(magnet) || strlen(magnet) > 8192)
        return 0;
    char* xt = magnetParam(magnet, "xt", "urn:btih:");
    if (!xt)
        xt = magnetParam(magnet, "xt", "urn:btmh:");
    if (!xt)
        return 0;
    char* hash = g_ascii_strdown(xt + 9, -1);
    g_free(xt);
    if (!asks)
        asks = g_ptr_array_new_with_free_func(askFree);
    for (unsigned i = 0; i < asks->len; i++) {
        PS5WKTorrentAsk* a = g_ptr_array_index(asks, i);
        if (!strcmp(a->hash, hash)) {
            g_free(hash);
            return a->id;
        }
    }
    if (asks->len >= ASKS_MAX) {
        g_free(hash);
        return 0;
    }
    PS5WKTorrentAsk* a = g_new0(PS5WKTorrentAsk, 1);
    a->id = nextAsk++;
    a->magnet = g_strdup(magnet);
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
