/* The browser's client for the daemon (apps/common/ps5torrent.c) on the
 * Mac: torrent-test.py's client() runs it against a daemon, or against a
 * port file it points elsewhere.
 *   client-test <dir> connect
 *   client-test <dir> <METHOD> <path> [json]
 * Prints "connect: ok <port>" or "connect: <why>", then for a request
 * "status <n>" and the body (or "status -1 <why>"). */
#include "../../apps/common/ps5torrent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: client-test <dir> connect | <METHOD> <path> [json]\n");
        return 2;
    }
    PS5TorrentConn conn;
    char why[128] = "";
    if (ps5torrent_connect(&conn, argv[1], 3000, why, sizeof why)) {
        printf("connect: %s\n", why);
        return 1;
    }
    printf("connect: ok %d\n", conn.port);
    if (!strcmp(argv[2], "connect"))
        return 0;
    if (argc < 4)
        return 2;
    char* body = NULL;
    int status = ps5torrent_request(&conn, argv[2], argv[3], argc > 4 ? argv[4] : NULL, 5000, &body, why, sizeof why);
    if (status < 0)
        printf("status -1 %s\n", why);
    else
        printf("status %d\n%s\n", status, body);
    free(body);
    char quoted[64];
    if (!ps5torrent_json_string(quoted, sizeof quoted, "a \"b\"\\\n") || strcmp(quoted, "\"a \\\"b\\\"\\\\\\u000a\""))
        printf("json_string: wrong: %s\n", quoted);
    return 0;
}
