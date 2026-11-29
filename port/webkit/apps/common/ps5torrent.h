/*
 * ps5torrent.h: talking to the torrent daemon, parallax-torrent.elf
 * (apps/torrent, TORRENT-PLAN.md), over its loopback HTTP + JSON API.
 *
 * The daemon writes the API port it got to <dir>/port once it is ready
 * (and removes it when it ends), and the token every request but
 * /api/status needs to <dir>/token. /api/status without the token answers
 * {"app":"parallax-torrent",...}: ps5torrent_connect checks that before
 * the token is ever sent, so another program on that port never gets it.
 *
 * POSIX sockets only, blocking with timeouts: call it from a worker
 * thread, never the main loop. Builds and is tested on the Mac
 * (port/webkit/test/torrent/client-test.c).
 */
#ifndef PS5TORRENT_H
#define PS5TORRENT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS5TORRENT_DIR "/data/ps5webkit/torrent"
#define PS5TORRENT_ELF "/app0/parallax-torrent.elf"

typedef struct {
    char dir[256];
    int port;       /* 0: not connected */
    char token[40];
} PS5TorrentConn;

/* Reads <dir>/port and <dir>/token and checks /api/status is the daemon's.
 * 0, or -1 with why ("not running": no port file). */
int ps5torrent_connect(PS5TorrentConn* conn, const char* dir, int timeout_ms, char* why, size_t why_size);

/* One request (json: the body, NULL for none). The HTTP status, or -1
 * (no answer: why). *body (free()) is the reply's body, "" if none; NULL on -1. */
int ps5torrent_request(const PS5TorrentConn* conn, const char* method, const char* path, const char* json, int timeout_ms,
    char** body, char* why, size_t why_size);

/* Whether <dir>/port exists (the daemon is up, or was killed without
 * ending: ps5torrent_connect tells). */
int ps5torrent_port_file(const char* dir);

/* A JSON string for s (quotes and escapes), into out; FALSE (0) if it doesn't fit. */
int ps5torrent_json_string(char* out, size_t size, const char* s);

#ifdef __cplusplus
}
#endif

#endif
