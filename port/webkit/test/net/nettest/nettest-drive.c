// The network fetch test (apps/common/nettest.c) on the Mac:
//   nettest-drive 'url=http://127.0.0.1:8782/bulk/64&count=2' [main]
// "main": on the default main context through ps5wk_net_test_start, as the
// title's thread=main does; else ps5wk_net_test (a context of its own).
// Built and run by test/net/net-test.sh selftest.
#include "nettest.h"

#include <glib.h>
#include <stdio.h>
#include <string.h>

static void say(const char* line, void* data)
{
    (void)data;
    puts(line);
}

static int result = 1;

static void ended(int failed, void* data)
{
    result = failed;
    g_main_loop_quit(data);
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s 'key=value&key=value' [main]\n", argv[0]);
        return 2;
    }
    if (argc > 2 && !strcmp(argv[2], "main")) {
        GMainLoop* loop = g_main_loop_new(NULL, FALSE);
        char* spec = g_strconcat(argv[1], "&thread=main", NULL);
        if (!ps5wk_net_test_start(spec, "mac main", say, NULL, ended, loop))
            g_main_loop_run(loop);
        g_free(spec);
        g_main_loop_unref(loop);
        return result;
    }
    return ps5wk_net_test(argv[1], "mac thread", say, NULL);
}
