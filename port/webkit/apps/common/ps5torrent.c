/* ps5torrent.c: see ps5torrent.h. */
#include "ps5torrent.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* the Mac: SO_NOSIGPIPE below */
#endif

#define REPLY_MAX (16 * 1024 * 1024)

static void setWhy(char* why, size_t size, const char* text)
{
    if (why && size)
        snprintf(why, size, "%s", text);
}

static long long nowMs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* A small file's first line (no newline), or 0. */
static int readLine(const char* path, char* out, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, out, size - 1);
    close(fd);
    if (n <= 0)
        return 0;
    out[n] = 0;
    out[strcspn(out, "\r\n")] = 0;
    return out[0] != 0;
}

int ps5torrent_port_file(const char* dir)
{
    char path[300];
    snprintf(path, sizeof path, "%s/port", dir);
    /* open(), not access(): in a PS5 title access() says no for files that
     * are there (apps/title/titlesys.c) */
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}

/* Connected to 127.0.0.1:port before the deadline, or -1. */
static int connectTo(int port, long long deadline, char* why, size_t whySize)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        setWhy(why, whySize, "no socket");
        return -1;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) {
        if (errno != EINPROGRESS) {
            setWhy(why, whySize, errno == ECONNREFUSED ? "nothing answers on its port" : "can't connect");
            close(fd);
            return -1;
        }
        struct pollfd p = { fd, POLLOUT, 0 };
        long long left = deadline - nowMs();
        int err = 0;
        socklen_t len = sizeof err;
        if (left <= 0 || poll(&p, 1, (int)left) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err) {
            setWhy(why, whySize, err == ECONNREFUSED ? "nothing answers on its port" : "no answer on its port");
            close(fd);
            return -1;
        }
    }
    return fd;
}

static int sendAll(int fd, const char* data, size_t size, long long deadline)
{
    size_t sent = 0;
    while (sent < size) {
        ssize_t n = send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { fd, POLLOUT, 0 };
            long long left = deadline - nowMs();
            if (left <= 0 || poll(&p, 1, (int)left) != 1)
                return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

int ps5torrent_request(const PS5TorrentConn* conn, const char* method, const char* path, const char* json, int timeoutMs,
    char** body, char* why, size_t whySize)
{
    *body = NULL;
    if (!conn->port) {
        setWhy(why, whySize, "not connected");
        return -1;
    }
    long long deadline = nowMs() + (timeoutMs > 0 ? timeoutMs : 5000);
    int fd = connectTo(conn->port, deadline, why, whySize);
    if (fd < 0)
        return -1;
    size_t length = json ? strlen(json) : 0;
    char head[512];
    int headLen = snprintf(head, sizeof head,
        "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n%s%s%sContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        method, path, conn->port, conn->token[0] ? "X-PS5WK-Token: " : "", conn->token, conn->token[0] ? "\r\n" : "", length);
    if (headLen <= 0 || (size_t)headLen >= sizeof head) {
        close(fd);
        setWhy(why, whySize, "request too long");
        return -1;
    }
    if (sendAll(fd, head, (size_t)headLen, deadline) || (length && sendAll(fd, json, length, deadline))) {
        close(fd);
        setWhy(why, whySize, "the request couldn't be sent");
        return -1;
    }
    size_t used = 0, cap = 8192;
    char* in = malloc(cap);
    int status = -1;
    for (;;) {
        if (used + 4096 + 1 > cap) {
            if (cap >= REPLY_MAX) {
                setWhy(why, whySize, "reply too big");
                break;
            }
            cap *= 2;
            char* bigger = realloc(in, cap);
            if (!bigger) {
                setWhy(why, whySize, "out of memory");
                break;
            }
            in = bigger;
        }
        ssize_t n = recv(fd, in + used, cap - used - 1, 0);
        if (n > 0) {
            used += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { fd, POLLIN, 0 };
            long long left = deadline - nowMs();
            if (left <= 0 || poll(&p, 1, (int)left) != 1) {
                setWhy(why, whySize, "no reply in time");
                break;
            }
            continue;
        }
        if (n < 0) {
            setWhy(why, whySize, "the connection failed");
            break;
        }
        /* closed: the whole reply is in */
        in[used] = 0;
        char* end = strstr(in, "\r\n\r\n");
        int code = 0;
        if (!end || sscanf(in, "HTTP/1.%*d %d", &code) != 1 || code < 100) {
            setWhy(why, whySize, "not an HTTP reply");
            break;
        }
        status = code;
        size_t from = (size_t)(end + 4 - in);
        *body = malloc(used - from + 1);
        if (*body) {
            memcpy(*body, in + from, used - from);
            (*body)[used - from] = 0;
        } else
            status = -1;
        break;
    }
    free(in);
    close(fd);
    return status;
}

int ps5torrent_connect(PS5TorrentConn* conn, const char* dir, int timeoutMs, char* why, size_t whySize)
{
    memset(conn, 0, sizeof *conn);
    snprintf(conn->dir, sizeof conn->dir, "%s", dir && *dir ? dir : PS5TORRENT_DIR);
    char path[300], text[64];
    snprintf(path, sizeof path, "%s/port", conn->dir);
    if (!readLine(path, text, sizeof text)) {
        setWhy(why, whySize, "not running");
        return -1;
    }
    int port = atoi(text);
    if (port < 1 || port > 65535) {
        setWhy(why, whySize, "a broken port file");
        return -1;
    }
    /* No token yet: the status answers without it, and it must be ours
     * before the token goes to that port. */
    conn->port = port;
    char* body = NULL;
    int status = ps5torrent_request(conn, "GET", "/api/status", NULL, timeoutMs, &body, why, whySize);
    int ours = status == 200 && body && strstr(body, "\"app\":\"parallax-torrent\"");
    free(body);
    if (!ours) {
        if (status >= 0)
            setWhy(why, whySize, "another program has its port");
        conn->port = 0;
        return -1;
    }
    snprintf(path, sizeof path, "%s/token", conn->dir);
    if (!readLine(path, text, sizeof text) || strlen(text) != 32) {
        setWhy(why, whySize, "no token");
        conn->port = 0;
        return -1;
    }
    snprintf(conn->token, sizeof conn->token, "%s", text);
    return 0;
}

int ps5torrent_json_string(char* out, size_t size, const char* s)
{
    size_t n = 0;
#define PUT(c)                    \
    do {                          \
        if (n + 1 >= size)        \
            return 0;             \
        out[n++] = (char)(c);     \
    } while (0)
    PUT('"');
    for (const unsigned char* p = (const unsigned char*)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') {
            PUT('\\');
            PUT(*p);
        } else if (*p < 0x20) {
            char esc[8];
            snprintf(esc, sizeof esc, "\\u%04x", *p);
            for (const char* e = esc; *e; e++)
                PUT(*e);
        } else
            PUT(*p);
    }
    PUT('"');
#undef PUT
    out[n] = 0;
    return 1;
}
