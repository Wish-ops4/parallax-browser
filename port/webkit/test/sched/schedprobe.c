/* schedprobe: how the console schedules payload threads (the WebProcess)
 * against the title's.
 *   CENSUS  every process: pid, name, CPU mask, rtprio, cores used over 2 s
 *           (kern.proc.pid run time; the kernel has no per-thread listing:
 *           KERN_PROC_INC_THREAD is ENOENT)
 *   SELF    this payload's mask and rtprio; a dependent loop pinned to each
 *           CPU in turn (refused or slow CPUs show where it may run, and
 *           which are busy); condition-variable ping-pong between two threads
 * Masks are 8 bytes: the kernel refuses CPU_SETSIZE/8 (32) with ERANGE.
 * Built with -DAPPLY_PID=<pid> -DAPPLY_MASK=<hex> it instead sets that
 * process's mask (every thread: CPU_WHICH_PID), with -DAPPLY_RT=<prio> also
 * its rtprio (FIFO class, Sony's 256..767 scale), prints before/after, exits. */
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
#include <sys/resource.h>
#include <sys/rtprio.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#define MASKSZ 8
static int ncpu = 16;

static double nowSec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
static uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static double tscPerUs;
static void calibrate(void)
{
    double t0 = nowSec(); uint64_t c0 = rdtsc();
    while (nowSec() - t0 < 0.1) { }
    double t1 = nowSec(); uint64_t c1 = rdtsc();
    tscPerUs = (c1 - c0) / ((t1 - t0) * 1e6);
}

static int getMask(int which, id_t id, uint64_t* out)
{
    uint64_t m[2] = { 0, 0 };
    if (cpuset_getaffinity(CPU_LEVEL_WHICH, which, id, MASKSZ, (cpuset_t*)m)) return errno;
    *out = m[0];
    return 0;
}
static int setMask(int which, id_t id, uint64_t mask)
{
    uint64_t m[2] = { mask, 0 };
    return cpuset_setaffinity(CPU_LEVEL_WHICH, which, id, MASKSZ, (cpuset_t*)m) ? errno : 0;
}
static int procInfo(int pid, struct kinfo_proc* k)
{
    static char buf[4096];
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
    size_t len = sizeof buf;
    if (sysctl(mib, 4, buf, &len, NULL, 0) < 0 || len < sizeof(*k) - 64) return -1;
    memcpy(k, buf, sizeof(*k));
    return 0;
}
static void printProc(const char* tag, int pid)
{
    struct kinfo_proc k;
    if (procInfo(pid, &k)) { printf("%s pid %d: no such process (errno %d)\n", tag, pid, errno); return; }
    uint64_t m = 0; int e = getMask(CPU_WHICH_PID, pid, &m);
    struct rtprio rp = { 0, 0 }; int re = rtprio(RTP_LOOKUP, pid, &rp) ? errno : 0;
    printf("%s pid %4d %-20s mask %#06llx (errno %d) rtprio type %d prio %d (errno %d) nice %d threads %d\n", tag, pid, k.ki_comm,
        (unsigned long long)m, e, rp.type, rp.prio, re, k.ki_nice, k.ki_numthreads);
}

#ifdef APPLY_PID
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printProc("BEFORE", APPLY_PID);
    printf("APPLY mask %#llx: errno %d\n", (unsigned long long)APPLY_MASK, setMask(CPU_WHICH_PID, APPLY_PID, APPLY_MASK));
#ifdef APPLY_RT
    struct rtprio rp = { RTP_PRIO_FIFO, APPLY_RT };
    printf("APPLY rtprio fifo %d: errno %d\n", APPLY_RT, rtprio(RTP_SET, APPLY_PID, &rp) ? errno : 0);
#endif
    printProc("AFTER", APPLY_PID);
    return 0;
}
#else

static volatile uint64_t sink;
static double spinMs(void)
{
    uint64_t x = 88172645463325252ull;
    double t0 = nowSec();
    for (int i = 0; i < 30000000; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; }
    sink = x;
    return (nowSec() - t0) * 1e3;
}

static volatile int spinCpu, spinDone, spinErr, spinCount;
static double spinRes[3];
static void* spinner(void* arg)
{
    (void)arg;
    spinErr = setMask(CPU_WHICH_TID, -1, 1ull << spinCpu);
    spinCount = 0;
    for (int i = 0; i < 3; i++) { spinRes[i] = spinMs(); spinCount++; }
    spinDone = 1;
    return NULL;
}

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static volatile int turn, stop;
static int peerCpu = -1;
static void* peer(void* arg)
{
    (void)arg;
    if (peerCpu >= 0) setMask(CPU_WHICH_TID, -1, 1ull << peerCpu);
    pthread_mutex_lock(&mu);
    while (!stop) {
        while (turn != 1 && !stop) pthread_cond_wait(&cv, &mu);
        turn = 0;
        pthread_cond_signal(&cv);
    }
    pthread_mutex_unlock(&mu);
    return NULL;
}
static int cmpd(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }
static void pingpong(const char* name, uint64_t selfMask, int cpuA, int cpuB)
{
    enum { N = 5000 };
    static double us[N];
    turn = 0; stop = 0; peerCpu = cpuB;
    setMask(CPU_WHICH_TID, -1, cpuA >= 0 ? 1ull << cpuA : selfMask);
    pthread_t t; pthread_create(&t, NULL, peer, NULL);
    usleep(20000);
    pthread_mutex_lock(&mu);
    for (int i = 0; i < N; i++) {
        uint64_t c0 = rdtsc();
        turn = 1;
        pthread_cond_signal(&cv);
        while (turn != 0) pthread_cond_wait(&cv, &mu);
        us[i] = (rdtsc() - c0) / tscPerUs;
    }
    stop = 1; pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    pthread_join(t, NULL);
    qsort(us, N, sizeof us[0], cmpd);
    double sum = 0; for (int i = 0; i < N; i++) sum += us[i];
    printf("PINGPONG %-22s round trip avg %.1f us, p50 %.1f, p90 %.1f, p99 %.1f, max %.0f\n",
        name, sum / N, us[N / 2], us[N * 9 / 10], us[N * 99 / 100], us[N - 1]);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    size_t len = sizeof ncpu;
    sysctlbyname("hw.ncpu", &ncpu, &len, NULL, 0);
    calibrate();
    printf("SCHED ncpu %d, TSC %.1f ticks per us, sizeof kinfo_proc %zu\n", ncpu, tscPerUs, sizeof(struct kinfo_proc));

#ifndef NO_CENSUS
    /* CENSUS: processes and the cores they used over 2 s */
    enum { MAXP = 4000 };
    static uint64_t run0[MAXP]; static char alive[MAXP];
    for (int pid = 1; pid < MAXP; pid++) {
        struct kinfo_proc k;
        if (procInfo(pid, &k)) continue;
        alive[pid] = 1; run0[pid] = k.ki_runtime;
    }
    double t0 = nowSec();
    sleep(2);
    double dt = nowSec() - t0;
    for (int pid = 1; pid < MAXP; pid++) {
        struct kinfo_proc k;
        if (!alive[pid] || procInfo(pid, &k)) continue;
        double cores = (k.ki_runtime - run0[pid]) / (dt * 1e6);
        uint64_t m = 0; int e = getMask(CPU_WHICH_PID, pid, &m);
        struct rtprio rp = { 0, 0 }; rtprio(RTP_LOOKUP, pid, &rp);
        printf("PROC pid %4d %-20s %3d thr, %.2f cores, mask %#06llx%s, rtprio %d/%d, nice %d, lastcpu %d\n", pid, k.ki_comm,
            k.ki_numthreads, cores, (unsigned long long)m, e ? " (?)" : "", rp.type, rp.prio, k.ki_nice, k.ki_lastcpu);
    }

#endif
    /* SELF */
    uint64_t self = 0; getMask(CPU_WHICH_TID, -1, &self);
    struct rtprio rp; rtprio_thread(RTP_LOOKUP, 0, &rp);
    printf("SELF pid %d: mask %#06llx, rtprio %d/%d, uid %d\n", getpid(), (unsigned long long)self, rp.type, rp.prio, getuid());
    printf("SPIN own mask: %.1f ms\n", spinMs());
    int e = setMask(CPU_WHICH_TID, -1, 0xffff);
    uint64_t wide = 0; getMask(CPU_WHICH_TID, -1, &wide);
    printf("SELF widen to 0xffff: errno %d, mask now %#06llx\n", e, (unsigned long long)wide);
    for (int c = 0; c < ncpu; c++) {
        if (!((self >> c) & 1)) continue;
        spinCpu = c; spinDone = 0;
        pthread_t t; pthread_create(&t, NULL, spinner, NULL);
        double w0 = nowSec();
        while (!spinDone && nowSec() - w0 < 3) usleep(10000);
        if (spinDone) { pthread_join(t, NULL); printf("SPIN cpu %2d: %.1f %.1f %.1f ms (pin errno %d)\n", c, spinRes[0], spinRes[1], spinRes[2], spinErr); }
        else { printf("SPIN cpu %2d: not done after 3 s (pin errno %d, %d of 3 loops finished)\n", c, spinErr, spinCount); pthread_detach(t); }
    }
    pingpong("own mask", self, -1, -1);
    pingpong("cpus 11 and 14", self, 11, 14);
    pingpong("cpus 14 and 15", self, 14, 15);
    pingpong("cpus 11 and 15", self, 11, 15);
    printf("SCHEDPROBE done\n");
    return 0;
}
#endif
