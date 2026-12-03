// Checks port/deps/patches/libsoup/0002 (cookie changes queued and written
// in one transaction) against a natively built, patched libsoup:
// cookie-db-test.sh builds and runs it. Argument: a directory to work in.
#include <libsoup/soup.h>
#include <sqlite3.h>
#include <stdio.h>

void soup_cookie_jar_db_ps5_flush_all(void);

static int fails;
#define CHECK(what, ok) do { if (ok) printf("PASS %s\n", what); else { printf("FAIL %s\n", what); fails++; } } while (0)

static int oneNumber(void* data, int argc, char** argv, char** names)
{
    (void)names;
    if (argc == 1 && argv[0])
        *(long*)data = strtol(argv[0], NULL, 10);
    return 0;
}

// What the file holds, read through a connection of our own.
static long inFile(const char* path, const char* sql)
{
    sqlite3* db = NULL;
    long n = -1;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK)
        sqlite3_exec(db, sql, oneNumber, &n, NULL);
    sqlite3_close(db);
    return n;
}

static void add(SoupCookieJar* jar, int i, const char* value)
{
    char name[32];
    g_snprintf(name, sizeof name, "c%d", i);
    soup_cookie_jar_add_cookie(jar, soup_cookie_new(name, value, "example.com", "/", 3600));
}

static void spin(int ms)
{
    gint64 end = g_get_monotonic_time() + ms * 1000;
    while (g_get_monotonic_time() < end)
        g_main_context_iteration(NULL, FALSE), g_usleep(2000);
}

static gboolean quitLoop(gpointer loop) { g_main_loop_quit(loop); return G_SOURCE_REMOVE; }

int main(int argc, char** argv)
{
    if (argc < 2)
        return 2;
    char* path = g_build_filename(argv[1], "cookies.sqlite", NULL);
    const char* count = "SELECT COUNT(*) FROM moz_cookies;";

    SoupCookieJar* jar = soup_cookie_jar_db_new(path, FALSE);
    for (int i = 0; i < 300; i++)
        add(jar, i, "one");
    GSList* held = soup_cookie_jar_all_cookies(jar);
    CHECK("the jar has the cookies at once", g_slist_length(held) == 300);
    g_slist_free_full(held, (GDestroyNotify)soup_cookie_free);
    long before = inFile(path, count);
    CHECK("nothing is written before the delay", before <= 0);
    spin(1400);
    CHECK("all of them are written after the delay", inFile(path, count) == 300);

    // A session cookie is never stored; neither is its replacement.
    soup_cookie_jar_add_cookie(jar, soup_cookie_new("session", "s", "example.com", "/", -1));
    // 300 replacements are 600 statements: more than may wait, so the
    // first 512 are written without the main loop.
    for (int i = 0; i < 300; i++)
        add(jar, i, "two");
    long two = inFile(path, "SELECT COUNT(*) FROM moz_cookies WHERE value='two';");
    CHECK("a full queue is written at once", two == 256);
    soup_cookie_jar_db_ps5_flush_all();
    CHECK("flush_all writes the rest", inFile(path, "SELECT COUNT(*) FROM moz_cookies WHERE value='two';") == 300);
    CHECK("replacing leaves one row per cookie", inFile(path, count) == 300);

    // A delete and an add of the same cookie keep their order.
    SoupCookie* gone = soup_cookie_new("c7", "two", "example.com", "/", 3600);
    soup_cookie_jar_delete_cookie(jar, gone);
    soup_cookie_free(gone);
    add(jar, 7, "three");
    add(jar, 8, "three");
    SoupCookie* gone8 = soup_cookie_new("c8", "three", "example.com", "/", 3600);
    soup_cookie_jar_delete_cookie(jar, gone8);
    soup_cookie_free(gone8);
    // Not flushed: finalizing the jar must write them.
    g_object_unref(jar);
    CHECK("finalize writes what waits", inFile(path, "SELECT COUNT(*) FROM moz_cookies WHERE name='c7' AND value='three';") == 1);
    CHECK("deleted last stays deleted", inFile(path, "SELECT COUNT(*) FROM moz_cookies WHERE name='c8';") == 0);
    CHECK("299 rows", inFile(path, count) == 299);
    soup_cookie_jar_db_ps5_flush_all(); // no jar left: must do nothing

    // A new jar reads them back.
    jar = soup_cookie_jar_db_new(path, FALSE);
    held = soup_cookie_jar_all_cookies(jar);
    CHECK("a new jar reads 299 cookies", g_slist_length(held) == 299);
    g_slist_free_full(held, (GDestroyNotify)soup_cookie_free);

    // The timer runs on the changing thread's own context when it has one.
    GMainContext* context = g_main_context_new();
    g_main_context_push_thread_default(context);
    add(jar, 1000, "own");
    g_main_context_pop_thread_default(context);
    spin(1300); // the default context: must not write it
    CHECK("the default context doesn't write another context's timer", inFile(path, "SELECT COUNT(*) FROM moz_cookies WHERE value='own';") == 0);
    GMainLoop* loop = g_main_loop_new(context, FALSE);
    GSource* stop = g_timeout_source_new(300);
    g_source_set_callback(stop, quitLoop, loop, NULL);
    g_source_attach(stop, context);
    g_main_loop_run(loop);
    CHECK("its own context does", inFile(path, "SELECT COUNT(*) FROM moz_cookies WHERE value='own';") == 1);

    // How long the changes take on the changing thread.
    gint64 start = g_get_monotonic_time();
    for (int i = 2000; i < 2400; i++)
        add(jar, i, "timed");
    gint64 queued = g_get_monotonic_time();
    soup_cookie_jar_db_ps5_flush_all();
    gint64 written = g_get_monotonic_time();
    printf("400 new cookies: %.1f ms to add, %.1f ms to write\n", (queued - start) / 1000.0, (written - queued) / 1000.0);
    CHECK("the timed ones are written", inFile(path, "SELECT COUNT(*) FROM moz_cookies WHERE value='timed';") == 400);
    g_object_unref(jar);

    printf(fails ? "%d failed\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
