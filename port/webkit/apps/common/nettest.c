// The network fetch test (spikes/16-network-in-title): the same libsoup
// requests, made the way WebKit's NetworkProcess makes them (one session,
// async sends and reads on one main context, 8 KB per read), timed where the
// NetworkProcess runs now and where it would run in the title. Development
// builds only (PS5WK_DEBUG_BUILD): the title runs it for POST /debug/net-test
// (apps/title/ps5browser.c) and ps5wk-child as the task payload "nettest".
//
// Three places, the same code:
//   a payload, a thread and a main context of its own   (now)
//   the title, a thread and a main context of its own   (the title's CPUs, nothing shared)
//   the title, on its main loop                         (what a NetworkProcess in the title gets:
//                                                        the loop the UI and the page's main thread use)
//
// A test is "key=value&key=value" (values percent-encoded):
//   url=<address>     http or https; required. test/net/net-serve.py on the
//                     Mac serves /bulk/<MB> and /small/<bytes> on the LAN.
//   mode=bulk         count requests one after another, each body read to its
//                     end: MB/s and CPU per MB (default)
//   mode=many         count requests, parallel in flight at once, on kept
//                     connections: requests/s and time per request
//   mode=conn         count requests one after another, each from a new
//                     session, so each makes a new connection: DNS, TCP and
//                     TLS times. TLS sessions are resumed after the first
//                     (glib-networking keeps them per process), as in the
//                     browser.
//   count=<n>         requests (default: bulk 3, many 200, conn 20; at most 100000)
//   parallel=<n>      many: in flight at once (default 6, at most 256)
//   perhost=<n>       connections per host (default 6, WebKit's)
//   read=<KB>         per read (default 8: NetworkDataTaskSoup's gDefaultReadBufferSize)
//   prio=<n>          GLib priority of the sends and reads (default 10: WPE's
//                     RunLoopSourcePriority::AsyncIONetwork)
//   http1=1           no HTTP/2 for these requests
//   insecure=1        any certificate is accepted (net-serve.py --tls makes its own)
//   timeout=<s>       for the whole test (default 120)
//   tick=<ms>         the loop probe's period (default 10; 0: none)
// thread= and proc= are the caller's (where the test runs).
//
// What the lines say. Per test: bytes, seconds, MB/s and requests/s; the
// time per request (median, 95th percentile, longest) and to the first byte;
// of the requests that made a connection, the DNS, TCP and TLS times; the
// CPU time of the thread the test ran on and of the whole process (TLS
// handshakes and name lookups run on GLib's pool threads; on the title's main
// loop the thread's time includes everything else the loop did); context
// switches; the longest wait for a read; and the loop probe: a timer every
// tick ms at the test's priority, and how late it fired (a loop that is busy
// with something else fires it late, and reads sockets late).
#ifdef PS5WK_DEBUG_BUILD
#include "nettest.h"

#include <ctype.h>
#include <glib.h>
#include <libsoup/soup.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>

const char* const ps5wk_net_test_keys[] = { "url", "mode", "count", "parallel", "perhost", "read", "prio", "http1", "insecure", "timeout",
    "tick", "thread", NULL };

typedef struct {
    double thread, process;
    long voluntary, involuntary;
    int perThread; // thread is this thread's (else the process's)
} Usage;

typedef struct {
    PS5WKNetTestSay say;
    void* data;
    PS5WKNetTestEnded ended;
    void* endedData;
    char process[48];
    char url[1024];
    char mode[8];
    unsigned count, parallel, perHost, readKB, timeoutS, tickMS;
    int priority, http1, insecure, conn, shared;

    SoupSession* session; // bulk, many
    GCancellable* cancellable;
    GSource* timeout;
    GSource* tick;
    unsigned started, inFlight, done, failed, timedOut;
    double begin;
    Usage before;

    guint64 bytes, reads;
    double longestReadWait;
    unsigned connections, http2;
    double firstTLS;
    GArray* total; // ms per request
    GArray* ttfb;
    GArray* dns; // of the requests that made a connection
    GArray* tcp;
    GArray* tls;

    double tickDue, tickWorst;
    unsigned ticks, ticksLate;
} Test;

typedef struct {
    Test* t;
    unsigned number;
    SoupSession* session;
    SoupMessage* message;
    GInputStream* body;
    char* buffer;
    double start, firstByte, readAsked, longestReadWait;
    guint64 bytes, reads;
} Request;

static void sayf(const Test* t, const char* format, ...) __attribute__((format(printf, 2, 3)));
static void sayf(const Test* t, const char* format, ...)
{
    char line[900];
    int n = snprintf(line, sizeof line, "[nettest] %s %d: ", t->process, (int)getpid());
    va_list args;
    va_start(args, format);
    vsnprintf(line + n, sizeof line - (size_t)n, format, args);
    va_end(args);
    t->say(line, t->data);
}

// The percent-decoded value of key in spec: 1 if it is there.
static int value(const char* spec, const char* key, char* out, size_t size)
{
    size_t keyLength = strlen(key);
    for (const char* p = spec; p && *p;) {
        size_t length = strcspn(p, "&");
        if (length > keyLength && !strncmp(p, key, keyLength) && p[keyLength] == '=') {
            size_t o = 0;
            for (const char* c = p + keyLength + 1; c < p + length && o + 1 < size; c++) {
                if (*c == '%' && c + 2 < p + length && isxdigit((unsigned char)c[1]) && isxdigit((unsigned char)c[2])) {
                    char hex[3] = { c[1], c[2], 0 };
                    out[o++] = (char)strtol(hex, NULL, 16);
                    c += 2;
                } else
                    out[o++] = *c;
            }
            out[o] = 0;
            return 1;
        }
        p += length;
        if (*p == '&')
            p++;
    }
    return 0;
}

static long number(const char* spec, const char* key, long fallback, long low, long high)
{
    char text[32];
    if (!value(spec, key, text, sizeof text) || !*text)
        return fallback;
    long n = strtol(text, NULL, 10);
    return n < low ? low : n > high ? high : n;
}

static double now(void)
{
    return (double)g_get_monotonic_time() / 1e6;
}

static double seconds(const struct timeval* t)
{
    return (double)t->tv_sec + (double)t->tv_usec / 1e6;
}

static Usage usage(void)
{
    Usage u = { 0, 0, 0, 0, 0 };
    struct rusage r;
    if (!getrusage(RUSAGE_SELF, &r))
        u.process = seconds(&r.ru_utime) + seconds(&r.ru_stime);
#ifdef RUSAGE_THREAD
    if (!getrusage(RUSAGE_THREAD, &r))
        u.perThread = 1;
#endif
    u.thread = seconds(&r.ru_utime) + seconds(&r.ru_stime);
    u.voluntary = r.ru_nvcsw;
    u.involuntary = r.ru_nivcsw;
    return u;
}

static int compareDoubles(const void* a, const void* b)
{
    double x = *(const double*)a, y = *(const double*)b;
    return x < y ? -1 : x > y;
}

// The value at share (0..1) of the sorted samples; 0 with none.
static double at(GArray* samples, double share)
{
    if (!samples->len)
        return 0;
    g_array_sort(samples, compareDoubles);
    guint index = (guint)(share * (double)(samples->len - 1) + 0.5);
    return g_array_index(samples, double, MIN(index, samples->len - 1));
}

static gboolean acceptAnyCertificate(SoupMessage* message, GTlsCertificate* certificate, GTlsCertificateFlags errors, gpointer data)
{
    (void)message;
    (void)certificate;
    (void)errors;
    (void)data;
    return TRUE;
}

// A session as WebKit's (SoupNetworkSession: 256 connections, 6 per host),
// without the content decoder, so the bytes read are the bytes sent.
static SoupSession* sessionFor(const Test* t)
{
    SoupSession* session = soup_session_new_with_options("user-agent", "ps5wk-nettest", "timeout", 60u, "idle-timeout", 115u,
        "max-conns", 256, "max-conns-per-host", (int)t->perHost, NULL);
    soup_session_remove_feature_by_type(session, SOUP_TYPE_CONTENT_DECODER);
    return session;
}

static void startRequests(Test* t);

static void finish(Test* t)
{
    const double elapsed = now() - t->begin;
    const Usage after = usage();
    const double mb = (double)t->bytes / 1048576.0;
    const unsigned ok = t->done - t->failed;
    const double threadCPU = after.thread - t->before.thread;

    sayf(t, "end: %u requests (%u failed%s), %.1f MB in %.2f s: %.1f MB/s, %.1f requests/s; %u HTTP/2; %llu reads (%.1f KB each), longest wait for a read %.0f ms",
        t->done, t->failed, t->timedOut ? ", out of time" : "", mb, elapsed, elapsed > 0 ? mb / elapsed : 0, elapsed > 0 ? ok / elapsed : 0,
        t->http2, (unsigned long long)t->reads, t->reads ? (double)t->bytes / 1024.0 / (double)t->reads : 0, t->longestReadWait * 1000);
    sayf(t, "end: per request: median %.1f ms, 95%% %.1f ms, longest %.1f ms; first byte: median %.1f ms, 95%% %.1f ms",
        at(t->total, 0.5), at(t->total, 0.95), at(t->total, 1), at(t->ttfb, 0.5), at(t->ttfb, 0.95));
    if (t->connections) {
        // The first handshake is a full one; later ones can resume its session.
        GArray* rest = g_array_new(FALSE, FALSE, sizeof(double));
        for (guint i = 1; i < t->tls->len; i++)
            g_array_append_val(rest, g_array_index(t->tls, double, i));
        sayf(t, "end: %u new connections: DNS median %.1f ms (longest %.1f), TCP median %.1f ms (longest %.1f), TLS first %.1f ms, the %u after it median %.1f ms (longest %.1f)",
            t->connections, at(t->dns, 0.5), at(t->dns, 1), at(t->tcp, 0.5), at(t->tcp, 1), t->firstTLS, rest->len, at(rest, 0.5), at(rest, 1));
        g_array_free(rest, TRUE);
    }
    sayf(t, "end: CPU: %s %.3f s (%.2f ms per MB, %.2f ms per request%s), process %.3f s; context switches %ld voluntary, %ld involuntary",
        after.perThread ? "this thread" : "the process (no per-thread usage here)", threadCPU, mb >= 1 ? threadCPU * 1000 / mb : 0,
        ok ? threadCPU * 1000 / ok : 0, t->shared ? "; includes the loop's other work" : "", after.process - t->before.process,
        after.voluntary - t->before.voluntary, after.involuntary - t->before.involuntary);
    if (t->tickMS)
        sayf(t, "end: loop probe (every %u ms, priority %d): %u ticks, %u of them 20 ms or more late, the latest by %.0f ms", t->tickMS,
            t->priority, t->ticks, t->ticksLate, t->tickWorst * 1000);

    if (t->timeout) {
        g_source_destroy(t->timeout);
        g_source_unref(t->timeout);
    }
    if (t->tick) {
        g_source_destroy(t->tick);
        g_source_unref(t->tick);
    }
    g_clear_object(&t->session);
    g_clear_object(&t->cancellable);
    g_array_free(t->total, TRUE);
    g_array_free(t->ttfb, TRUE);
    g_array_free(t->dns, TRUE);
    g_array_free(t->tcp, TRUE);
    g_array_free(t->tls, TRUE);
    PS5WKNetTestEnded ended = t->ended;
    void* endedData = t->endedData;
    const int failed = t->failed || t->timedOut;
    g_free(t);
    ended(failed, endedData);
}

static void requestEnded(Request* r, const char* error)
{
    Test* t = r->t;
    const double end = now();
    const double totalMS = (end - r->start) * 1000;
    t->done++;
    t->inFlight--;
    t->bytes += r->bytes;
    t->reads += r->reads;
    t->longestReadWait = MAX(t->longestReadWait, r->longestReadWait);

    char connection[160] = "a kept connection";
    const char* version = soup_message_get_http_version(r->message) == SOUP_HTTP_2_0 ? "HTTP/2" : "HTTP/1.1";
    if (error) {
        t->failed++;
        if (t->failed <= 5)
            sayf(t, "request %u FAILED after %.0f ms and %.1f MB: %s", r->number, totalMS, (double)r->bytes / 1048576.0, error);
    } else {
        double ttfb = (r->firstByte - r->start) * 1000;
        SoupMessageMetrics* m = soup_message_get_metrics(r->message);
        if (m) {
            const guint64 requestStart = soup_message_metrics_get_request_start(m), responseStart = soup_message_metrics_get_response_start(m);
            if (requestStart && responseStart >= requestStart)
                ttfb = (double)(responseStart - requestStart) / 1000.0;
            const guint64 connectStart = soup_message_metrics_get_connect_start(m), connectEnd = soup_message_metrics_get_connect_end(m);
            const guint64 tlsStart = soup_message_metrics_get_tls_start(m);
            if (connectStart && connectEnd >= connectStart) {
                const guint64 dnsStart = soup_message_metrics_get_dns_start(m), dnsEnd = soup_message_metrics_get_dns_end(m);
                double dns = dnsStart && dnsEnd >= dnsStart ? (double)(dnsEnd - dnsStart) / 1000.0 : 0;
                double tcp = (double)((tlsStart ? tlsStart : connectEnd) - connectStart) / 1000.0;
                double tls = tlsStart ? (double)(connectEnd - tlsStart) / 1000.0 : 0;
                if (!t->connections)
                    t->firstTLS = tls;
                t->connections++;
                g_array_append_val(t->dns, dns);
                g_array_append_val(t->tcp, tcp);
                g_array_append_val(t->tls, tls);
                snprintf(connection, sizeof connection, "a new connection (DNS %.1f ms, TCP %.1f ms, TLS %.1f ms)", dns, tcp, tls);
            }
        }
        if (soup_message_get_http_version(r->message) == SOUP_HTTP_2_0)
            t->http2++;
        g_array_append_val(t->total, totalMS);
        g_array_append_val(t->ttfb, ttfb);
        if (t->count <= 20) {
            const double mb = (double)r->bytes / 1048576.0;
            sayf(t, "request %u: %.2f MB in %.0f ms (%.1f MB/s), first byte after %.1f ms, %llu reads, longest wait for one %.0f ms, %s on %s", r->number,
                mb, totalMS, totalMS > 0 ? mb * 1000 / totalMS : 0, ttfb, (unsigned long long)r->reads, r->longestReadWait * 1000, version, connection);
        }
    }

    g_clear_object(&r->body);
    g_object_unref(r->message);
    g_object_unref(r->session);
    g_free(r->buffer);
    g_free(r);

    if (t->done >= t->count || (t->timedOut && !t->inFlight)) {
        finish(t);
        return;
    }
    startRequests(t);
}

static void readMore(Request* r);

static void onRead(GObject* source, GAsyncResult* result, gpointer data)
{
    Request* r = data;
    GError* error = NULL;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);
    r->longestReadWait = MAX(r->longestReadWait, now() - r->readAsked);
    if (n < 0) {
        requestEnded(r, error ? error->message : "the read failed");
        g_clear_error(&error);
        return;
    }
    if (!n) {
        requestEnded(r, NULL);
        return;
    }
    r->bytes += (guint64)n;
    r->reads++;
    readMore(r);
}

static void readMore(Request* r)
{
    r->readAsked = now();
    g_input_stream_read_async(r->body, r->buffer, (gsize)r->t->readKB * 1024, r->t->priority, r->t->cancellable, onRead, r);
}

static void onSent(GObject* source, GAsyncResult* result, gpointer data)
{
    Request* r = data;
    GError* error = NULL;
    r->body = soup_session_send_finish(SOUP_SESSION(source), result, &error);
    r->firstByte = now();
    if (!r->body) {
        requestEnded(r, error ? error->message : "the request failed");
        g_clear_error(&error);
        return;
    }
    const guint status = soup_message_get_status(r->message);
    if (status < 200 || status > 299) {
        char text[64];
        snprintf(text, sizeof text, "the server answered %u", status);
        requestEnded(r, text);
        return;
    }
    readMore(r);
}

static void startRequests(Test* t)
{
    while (!t->timedOut && t->started < t->count && t->inFlight < t->parallel) {
        Request* r = g_new0(Request, 1);
        r->t = t;
        r->number = ++t->started;
        r->session = t->conn ? sessionFor(t) : g_object_ref(t->session);
        r->message = soup_message_new("GET", t->url);
        r->buffer = g_malloc((gsize)t->readKB * 1024);
        soup_message_add_flags(r->message, SOUP_MESSAGE_COLLECT_METRICS);
        if (t->http1)
            soup_message_set_force_http1(r->message, TRUE);
        if (t->insecure)
            g_signal_connect(r->message, "accept-certificate", G_CALLBACK(acceptAnyCertificate), NULL);
        t->inFlight++;
        r->start = now();
        soup_session_send_async(r->session, r->message, t->priority, t->cancellable, onSent, r);
    }
}

static gboolean onTimeout(gpointer data)
{
    Test* t = data;
    t->timedOut = 1;
    sayf(t, "out of time after %u s: %u of %u requests done, %u in flight", t->timeoutS, t->done, t->count, t->inFlight);
    if (!t->inFlight) {
        finish(t); // destroys this source
        return G_SOURCE_REMOVE;
    }
    g_cancellable_cancel(t->cancellable); // each request in flight ends with an error, the last one finishes
    return G_SOURCE_REMOVE;
}

static gboolean onTick(gpointer data)
{
    Test* t = data;
    const double late = now() - t->tickDue;
    t->ticks++;
    if (late >= 0.02)
        t->ticksLate++;
    t->tickWorst = MAX(t->tickWorst, late);
    t->tickDue = now() + t->tickMS / 1000.0;
    return G_SOURCE_CONTINUE;
}

int ps5wk_net_test_start(const char* spec, const char* process, PS5WKNetTestSay say, void* data, PS5WKNetTestEnded ended, void* endedData)
{
    Test* t = g_new0(Test, 1);
    t->say = say;
    t->data = data;
    t->ended = ended;
    t->endedData = endedData;
    g_strlcpy(t->process, process ? process : "?", sizeof t->process);
    if (!value(spec, "mode", t->mode, sizeof t->mode))
        strcpy(t->mode, "bulk");
    const int many = !strcmp(t->mode, "many");
    t->conn = !strcmp(t->mode, "conn");
    char thread[16] = "";
    value(spec, "thread", thread, sizeof thread);
    t->shared = !strcmp(thread, "main");

    GUri* uri = value(spec, "url", t->url, sizeof t->url) ? g_uri_parse(t->url, SOUP_HTTP_URI_FLAGS, NULL) : NULL;
    const int http = uri && (!strcmp(g_uri_get_scheme(uri), "http") || !strcmp(g_uri_get_scheme(uri), "https")) && g_uri_get_host(uri);
    if (uri)
        g_uri_unref(uri);
    if (!http || (!many && !t->conn && strcmp(t->mode, "bulk"))) {
        sayf(t, "not started: %s (%s)", http ? "mode is bulk, many or conn" : "url= must be an http or https address", spec);
        g_free(t);
        return -1;
    }

    t->count = (unsigned)number(spec, "count", many ? 200 : t->conn ? 20 : 3, 1, 100000);
    t->parallel = many ? (unsigned)number(spec, "parallel", 6, 1, 256) : 1;
    t->perHost = (unsigned)number(spec, "perhost", 6, 1, 256);
    t->readKB = (unsigned)number(spec, "read", 8, 1, 4096);
    t->priority = (int)number(spec, "prio", 10, -1000, 1000);
    t->http1 = number(spec, "http1", 0, 0, 1) != 0;
    t->insecure = number(spec, "insecure", 0, 0, 1) != 0;
    t->timeoutS = (unsigned)number(spec, "timeout", 120, 1, 3600);
    t->tickMS = (unsigned)number(spec, "tick", 10, 0, 1000);

    t->total = g_array_new(FALSE, FALSE, sizeof(double));
    t->ttfb = g_array_new(FALSE, FALSE, sizeof(double));
    t->dns = g_array_new(FALSE, FALSE, sizeof(double));
    t->tcp = g_array_new(FALSE, FALSE, sizeof(double));
    t->tls = g_array_new(FALSE, FALSE, sizeof(double));
    t->cancellable = g_cancellable_new();
    if (!t->conn)
        t->session = sessionFor(t);

    // The thread-default context, which libsoup uses too; NULL: the default one.
    GMainContext* context = g_main_context_get_thread_default();
    t->timeout = g_timeout_source_new_seconds(t->timeoutS);
    g_source_set_callback(t->timeout, onTimeout, t, NULL);
    g_source_attach(t->timeout, context);
    if (t->tickMS) {
        t->tick = g_timeout_source_new(t->tickMS);
        g_source_set_priority(t->tick, t->priority);
        g_source_set_callback(t->tick, onTick, t, NULL);
        g_source_attach(t->tick, context);
        t->tickDue = now() + t->tickMS / 1000.0;
    }

    sayf(t, "start: mode=%s, %u requests%s of %s; %u KB per read, priority %d, %u connections per host%s%s; on %s; libsoup %u.%u.%u", t->mode, t->count,
        many ? "" : " one after another", t->url, t->readKB, t->priority, t->perHost, t->http1 ? ", HTTP/1.1 only" : "",
        t->insecure ? ", any certificate" : "", t->shared ? "the main loop, shared with all it does" : "a thread and main context of its own",
        soup_get_major_version(), soup_get_minor_version(), soup_get_micro_version());
    if (many)
        sayf(t, "start: %u in flight at once", t->parallel);
    t->begin = now();
    t->before = usage();
    startRequests(t);
    return 0;
}

typedef struct {
    GMainLoop* loop;
    int failed;
} Blocking;

static void blockingEnded(int failed, void* data)
{
    Blocking* b = data;
    b->failed = failed;
    g_main_loop_quit(b->loop);
}

int ps5wk_net_test(const char* spec, const char* process, PS5WKNetTestSay say, void* data)
{
    GMainContext* context = g_main_context_new();
    g_main_context_push_thread_default(context);
    Blocking b = { g_main_loop_new(context, FALSE), 1 };
    if (!ps5wk_net_test_start(spec, process, say, data, blockingEnded, &b))
        g_main_loop_run(b.loop);
    // What libsoup still has queued for this context (closing connections).
    while (g_main_context_iteration(context, FALSE)) { }
    g_main_loop_unref(b.loop);
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
    return b.failed;
}
#endif
