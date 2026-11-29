/*
 * Torrents (ps5browser): the browser's side of the torrent daemon,
 * parallax-torrent.elf (apps/torrent; port/webkit/TORRENT-PLAN.md).
 *
 * The daemon is a resident payload of its own: it keeps downloading and
 * seeding after the browser closes, and ends itself once it has nothing
 * left to do. The browser starts it (from /app0) only when there is work:
 * a torrent added while it isn't running, or unfinished torrents from
 * before when the browser opens (its torrents.json says so). A worker
 * thread talks to it (apps/common/ps5torrent.c) and keeps the list; the
 * Downloads list (downloads.c) shows the rows and the dialogs.
 *
 * Main thread, except where it says otherwise.
 */
#pragma once

#include <glib.h>

typedef struct {
    char* id;        /* the info hash, hex */
    char* name;
    char* state;     /* "metadata" "checking" "queued" "downloading" "seeding" "paused" "finished" "error" */
    double progress; /* 0..1 */
    gint64 size, done;
    double down, up; /* bytes/s */
    int peers, seeds;
    double eta;      /* s, < 0: not known */
    char* savePath;
    char* path;      /* the one file, or the torrent's folder ("" until its metadata) */
    int files;
    char* error;     /* "" none */
    double ratio;
    gint64 uploaded, downloaded;
    gint64 added, completed; /* Unix seconds (0: not yet) */
} PS5WKTorrent;

/* A magnet link a page opened, or a .torrent a page gave, waiting for
 * "Add this torrent?" (downloads.c's dialog). */
typedef struct {
    unsigned id;
    char* magnet; /* NULL for a .torrent */
    char* name;   /* its dn= or the torrent's name, else the info hash */
    char* hash;   /* the info hash: the link's (40 hex, 32 base32, a btmh); a .torrent's v1 (or v2) in hex */
    /* a .torrent: */
    char* file;        /* its path */
    char* folder;      /* where its files go unless another is chosen */
    unsigned download; /* the download it came as (downloads.c), 0 none */
    gint64 size;       /* its files together, -1 not known */
    int count;         /* how many */
    char* sample;      /* the first few, ", " between */
    char* top;         /* what it makes in the folder: the file, or the folder of them ("" not known) */
} PS5WKTorrentAsk;

/* Main loop, at start (after downloads.c's init): changed runs on the main
 * loop whenever the list or the daemon's state changes. */
void ps5wk_torrents_init(void (*changed)(void));
/* The setting (on by default): off, a .torrent is saved like any other
 * file and a magnet link only says so; the daemon isn't started (a running
 * one is asked to end) and its torrents wait. Any thread. */
gboolean ps5wk_torrents_enabled(void);

/* The settings (console-wide, /data/ps5webkit/torrents.ini; the daemon
 * gets them each time the browser connects to it, and when they change),
 * for the Settings page and /dlm, with what the daemon said last:
 * {"enabled","keepRunning","downloadLimit","uploadLimit" (KiB/s, 0 none),
 * "seed","seedRatio" (0: no limit),"seedMinutes" (0: no limit),"dht",
 * "upnp","encryption" ("enabled" "forced" "disabled"),"games" (while
 * a game runs: "slow" "pause" "on"),"peerPort" (0: the daemon's own),
 * "service":{"inBuild","running","starting","apiPort","peerPort",
 * "dhtNodes","version","game" (the app in front, or null)}}. Any thread
 * (g_free). */
char* ps5wk_torrents_settings_json(void);
/* Changes those named in params (the same names; bools 1/0): NULL, or why
 * not (nothing changed then). */
const char* ps5wk_torrents_set(GHashTable* params);
/* The browser's default download folder (this PS5 user's, or the one
 * chosen): the daemon's save_path, where torrents added from its LAN page
 * go. Main thread. */
void ps5wk_torrents_set_folder(const char* dir);
/* The browser is closing: with "keep running" off (or torrents off), the
 * daemon is asked to end (its torrents carry on at the next start). */
void ps5wk_torrents_wind_down(void);
/* A magnet: address. */
gboolean ps5wk_torrents_is_magnet(const char* uri);

/* The daemon answers now. */
gboolean ps5wk_torrents_running(void);
/* The port of the service's page for other devices while it runs and
 * listens on the LAN (no push-off at its start), else 0. Any thread. */
int ps5wk_torrents_lan_port(void);
/* It is being started (the first add waits for it). */
gboolean ps5wk_torrents_starting(void);

/* The torrents, newest first (added). Valid until the next main loop turn. */
unsigned ps5wk_torrents_count(void);
const PS5WKTorrent* ps5wk_torrents_at(unsigned index);
const PS5WKTorrent* ps5wk_torrents_find(const char* id);
/* Downloading, checking or getting its metadata (not paused, not done). */
gboolean ps5wk_torrent_busy(const PS5WKTorrent* t);
/* All its data is in (seeding, finished, or paused when complete). */
gboolean ps5wk_torrent_complete(const PS5WKTorrent* t);

/* Magnet links waiting for "Add torrent?" (oldest first). ask returns its
 * id, 0 when it isn't a magnet link the daemon could take (or too many
 * wait); the same link twice gives the same one. */
unsigned ps5wk_torrents_ask(const char* magnet);
/* A .torrent (16 MiB at most) to ask about: its id, 0 if it can't be read
 * as one or eight wait already (*full). The same torrent asked about
 * already: that one's id. */
unsigned ps5wk_torrents_ask_file(const char* path, const char* folder, unsigned download, gboolean* full);
unsigned ps5wk_torrents_ask_count(void);
const PS5WKTorrentAsk* ps5wk_torrents_ask_at(unsigned index);
const PS5WKTorrentAsk* ps5wk_torrents_ask_find(unsigned id);
void ps5wk_torrents_ask_drop(unsigned id);

/* What the daemon said (main loop): error NULL when it worked; id the
 * torrent's; existing: it was in the list already. */
typedef void (*PS5WKTorrentDone)(const char* error, const char* id, gboolean existing, gpointer user);
/* Adds (the daemon started first if need be): a magnet link, or a .torrent
 * file by its path, its files into savePath. */
void ps5wk_torrents_add_magnet(const char* magnet, const char* savePath, PS5WKTorrentDone done, gpointer user);
void ps5wk_torrents_add_file(const char* path, const char* savePath, PS5WKTorrentDone done, gpointer user);
/* "pause", "resume", "recheck", "remove" (deleteFiles: its files too).
 * Resume starts the daemon if it isn't running. done may be NULL. */
void ps5wk_torrents_action(const char* id, const char* action, gboolean deleteFiles, PS5WKTorrentDone done, gpointer user);

/* The Downloads list is shown: the rows are asked for at once, then every
 * second while drawn says they are on screen (each torrent row drawn). */
void ps5wk_torrents_shown(void);
void ps5wk_torrents_drawn(void);
