/*
 * titlert.c - stdout and stderr into a file.
 *
 * The retired ps5-opengl build got this from ps5-opengl's
 * native-app/runtime_shims.c, with __assert, openlog, popen and pclose,
 * which libc.a has as well; the title keeps only the log: what is printed
 * before titlelog.c takes stderr over, and stdout after.
 */
#include <stdio.h>

__attribute__((constructor)) static void titleOpenLog(void)
{
    static const char path[] = "/download0/ps5browser.log";
    /* Emptied, then both streams append, so neither writes over the other. */
    FILE* stream = freopen(path, "w", stdout);
    if (stream)
        stream = freopen(path, "a", stdout);
    if (stream)
        setvbuf(stream, NULL, _IONBF, 0);
    stream = freopen(path, "a", stderr);
    if (stream)
        setvbuf(stream, NULL, _IONBF, 0);
}
