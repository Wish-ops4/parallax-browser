/* smtprobe: which of a payload's CPUs share a physical core (SMT siblings)?
 *   TOPOLOGY  a thread pinned to each CPU in turn reads CPUID: leaf 1 EBX[31:24]
 *             (initial APIC ID), leaf 0xB EDX (x2APIC ID), leaf 0x8000001E
 *             (extended APIC ID; EBX[7:0] core ID, EBX[15:8] threads per
 *             core - 1). Siblings share the core ID.
 *   ALONE     a high-throughput integer loop (8 independent xorshift chains,
 *             enough to fill the core's ALUs) pinned to each CPU, alone
 *   PAIRS     the same loop on two CPUs at once: siblings slow each other
 *             down (~1.5-2x), separate cores do not
 *   LATENCY   the same pairs with one dependent chain (latency-bound code,
 *             which SMT barely affects), for contrast
 * A run that does not finish in 3 s is reported STARVED (the title's CPUs).
 * Masks are 8 bytes (the kernel refuses CPU_SETSIZE/8 with ERANGE).
 *   make -C port/webkit/test/sched smtprobe.elf && tools/send.sh port/webkit/test/sched/smtprobe.elf */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/cpuset.h>

#define MASKSZ 8
#define REPS 5

static double nowSec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
static int pinSelf(int cpu)
{
    uint64_t m[2] = { 1ull << cpu, 0 };
    return cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, MASKSZ, (cpuset_t*)m) ? errno : 0;
}
static uint64_t selfMask(void)
{
    uint64_t m[2] = { 0, 0 };
    cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, MASKSZ, (cpuset_t*)m);
    return m[0];
}
static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

static volatile uint64_t sink;
/* 8 independent chains: throughput-bound. */
static double wideMs(void)
{
    uint64_t a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8;
    double t0 = nowSec();
    for (int i = 0; i < 6000000; i++) {
#define XS(x) x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        XS(a) XS(b) XS(c) XS(d) XS(e) XS(f) XS(g) XS(h)
#undef XS
        __asm__ volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(e), "+r"(f), "+r"(g), "+r"(h));
    }
    sink = a ^ b ^ c ^ d ^ e ^ f ^ g ^ h;
    return (nowSec() - t0) * 1e3;
}
/* One dependent chain: latency-bound. */
static double narrowMs(void)
{
    uint64_t x = 88172645463325252ull;
    double t0 = nowSec();
    for (int i = 0; i < 20000000; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        __asm__ volatile("" : "+r"(x));
    }
    sink = x;
    return (nowSec() - t0) * 1e3;
}

struct job {
    int cpu, wide, pinErr;
    volatile int ready, done;
    double ms[REPS];
    volatile int *go;
};
static void* runner(void* arg)
{
    struct job* j = arg;
    j->pinErr = pinSelf(j->cpu);
    j->ready = 1;
    while (!*j->go) { }
    for (int r = 0; r < REPS; r++)
        j->ms[r] = j->wide ? wideMs() : narrowMs();
    j->done = 1;
    return NULL;
}
static int cmpd(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }
static double median(double* v) { double t[REPS]; memcpy(t, v, sizeof t); qsort(t, REPS, sizeof t[0], cmpd); return t[REPS / 2]; }

/* Runs the loop on n CPUs at once; returns 0, or -1 if a thread starved
 * (left running: the process exits at the end). res[i] = median ms. */
static int runSet(const int* cpus, int n, int wide, double* res, int* pinErr)
{
    static volatile int go;
    struct job* jobs = calloc(n, sizeof *jobs);
    go = 0;
    for (int i = 0; i < n; i++) {
        jobs[i].cpu = cpus[i]; jobs[i].wide = wide; jobs[i].go = &go;
        pthread_t t; pthread_create(&t, NULL, runner, &jobs[i]); pthread_detach(t);
    }
    double t0 = nowSec();
    for (int i = 0; i < n; i++)
        while (!jobs[i].ready && nowSec() - t0 < 2) usleep(1000);
    go = 1;
    t0 = nowSec();
    int ok = 1;
    for (int i = 0; i < n; i++) {
        while (!jobs[i].done && nowSec() - t0 < 3.0 + REPS) usleep(2000);
        if (!jobs[i].done) ok = 0;
    }
    for (int i = 0; i < n; i++) {
        res[i] = jobs[i].done ? median(jobs[i].ms) : -1;
        pinErr[i] = jobs[i].pinErr;
    }
    if (ok) free(jobs); /* else leaked: a starved thread still uses it */
    return ok ? 0 : -1;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    uint64_t mask = selfMask();
    printf("SMT probe: payload mask %#06llx\n", (unsigned long long)mask);
    int cpus[16], n = 0;
    for (int c = 0; c < 16; c++)
        if (mask & (1ull << c)) cpus[n++] = c;

    /* TOPOLOGY */
    uint32_t r[4];
    cpuid(0, 0, r);
    uint32_t maxLeaf = r[0];
    cpuid(0x80000000u, 0, r);
    uint32_t maxExt = r[0];
    printf("CPUID max leaf %#x, max extended %#x\n", maxLeaf, maxExt);
    for (int i = 0; i < n; i++) {
        int c = cpus[i];
        int e = pinSelf(c);
        if (e) { printf("TOPO cpu %2d: pin errno %d\n", c, e); continue; }
        usleep(2000);
        uint32_t l1[4], lb[4] = { 0 }, le[4] = { 0 };
        cpuid(1, 0, l1);
        if (maxLeaf >= 0xb) cpuid(0xb, 0, lb);
        if (maxExt >= 0x8000001eu) cpuid(0x8000001eu, 0, le);
        printf("TOPO cpu %2d: apic %3u, x2apic %3u, ext apic %3u, core id %3u, threads/core %u, node %u\n", c,
            l1[1] >> 24, lb[3], le[0], le[1] & 0xff, ((le[1] >> 8) & 0xff) + 1, le[2] & 0xff);
    }
    pinSelf(cpus[0]); /* the main thread stays out of the way below */
    {
        uint64_t m[2] = { mask, 0 };
        cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, MASKSZ, (cpuset_t*)m);
    }

    for (int wide = 1; wide >= 0; wide--) {
        const char* kind = wide ? "WIDE (8 chains)" : "NARROW (1 chain)";
        double alone[16] = { 0 };
        int usable[16] = { 0 };
        for (int i = 0; i < n; i++) {
            double res; int pe;
            int rc = runSet(&cpus[i], 1, wide, &res, &pe);
            if (pe) { printf("ALONE %s cpu %2d: pin errno %d\n", kind, cpus[i], pe); continue; }
            if (rc) { printf("ALONE %s cpu %2d: STARVED (not done after %d s)\n", kind, cpus[i], 3 + REPS); continue; }
            alone[i] = res; usable[i] = 1;
            printf("ALONE %s cpu %2d: %.1f ms\n", kind, cpus[i], res);
        }
        for (int i = 0; i < n; i++) {
            for (int k = i + 1; k < n; k++) {
                if (!usable[i] || !usable[k]) continue;
                int set[2] = { cpus[i], cpus[k] };
                double res[2]; int pe[2];
                if (runSet(set, 2, wide, res, pe)) {
                    printf("PAIR %s cpus %2d+%2d: STARVED\n", kind, set[0], set[1]);
                    continue;
                }
                printf("PAIR %s cpus %2d+%2d: %.1f / %.1f ms, slowdown %.2fx / %.2fx\n", kind, set[0], set[1], res[0], res[1],
                    res[0] / alone[i], res[1] / alone[k]);
            }
        }
    }
    printf("SMT probe done\n");
    fflush(stdout);
    _exit(0);
}
