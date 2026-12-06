/* unlockprobe: what lets a payload thread run on the title's CPUs (0-12)?
 * A payload's mask is 0xea00 (CPUs 9 11 13 14 15, like the system daemons);
 * widening it is EPERM, and while a title runs a thread pinned to 9 or 11
 * gets no CPU at all (schedprobe). Steps, each followed by a run test on
 * CPUs 0 4 8 9 11 12 13 14 (a 30M-iteration loop, 2 s watchdog):
 *   A  uid/ruid/svuid 0, then widen the mask to 0x1fff and 0xffff
 *   B  join the title's cpuset (cpuset_setid to its set id)
 *   C  the title's authid
 * Only this process is changed. Usage: UNLOCK_TITLE_PID=<pid of eboot.bin>. */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/cpuset.h>
#include <sys/rtprio.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <ps5/kernel.h>

#ifndef UNLOCK_TITLE_PID
#error UNLOCK_TITLE_PID
#endif
#define MASKSZ 8

static double nowSec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
static int getMask(int level, int which, id_t id, uint64_t* out)
{
    uint64_t m[2] = { 0, 0 };
    if (cpuset_getaffinity(level, which, id, MASKSZ, (cpuset_t*)m)) return errno;
    *out = m[0];
    return 0;
}
static int setMask(int which, id_t id, uint64_t mask)
{
    uint64_t m[2] = { mask, 0 };
    return cpuset_setaffinity(CPU_LEVEL_WHICH, which, id, MASKSZ, (cpuset_t*)m) ? errno : 0;
}

static volatile uint64_t sink;
static volatile int spinCpu, spinDone, spinErr;
static volatile double spinRes;
static void* spinner(void* arg)
{
    (void)arg;
    spinErr = setMask(CPU_WHICH_TID, -1, 1ull << spinCpu);
    uint64_t x = 88172645463325252ull;
    double t0 = nowSec();
    for (int i = 0; i < 30000000; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; }
    sink = x;
    spinRes = (nowSec() - t0) * 1e3;
    spinDone = 1;
    return NULL;
}
static void runTest(const char* step)
{
    static const int cpus[] = { 0, 4, 8, 9, 11, 12, 13, 14 };
    char line[512]; int n = snprintf(line, sizeof line, "RUN %-14s", step);
    for (unsigned i = 0; i < sizeof cpus / sizeof cpus[0]; i++) {
        spinCpu = cpus[i]; spinDone = 0; spinErr = 0;
        pthread_t t; pthread_create(&t, NULL, spinner, NULL);
        double w0 = nowSec();
        while (!spinDone && nowSec() - w0 < 2) usleep(5000);
        if (spinDone) { pthread_join(t, NULL); n += snprintf(line + n, sizeof line - n, " %d:%s%.0f", cpus[i], spinErr ? "pinErr," : "", spinRes); }
        else { pthread_detach(t); n += snprintf(line + n, sizeof line - n, " %d:%s", cpus[i], spinErr ? "pinErr" : "STARVED"); }
    }
    printf("%s  (ms per loop; full speed ~55)\n", line);
}
static void state(const char* step)
{
    uint64_t m = 0, root = 0; int e1 = getMask(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, &m), e2 = getMask(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, &root);
    cpusetid_t set = -1, rset = -1;
    cpuset_getid(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, &set);
    cpuset_getid(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, &rset);
    printf("STATE %-14s uid %d authid %#llx mask %#06llx (e %d) root mask %#06llx (e %d) set %d root set %d\n", step, getuid(),
        (unsigned long long)kernel_get_ucred_authid(getpid()), (unsigned long long)m, e1, (unsigned long long)root, e2, set, rset);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    int tp = UNLOCK_TITLE_PID;
    uint64_t tm = 0, troot = 0; cpusetid_t tset = -1, trset = -1;
    int e1 = getMask(CPU_LEVEL_WHICH, CPU_WHICH_PID, tp, &tm), e2 = getMask(CPU_LEVEL_ROOT, CPU_WHICH_PID, tp, &troot);
    int e3 = cpuset_getid(CPU_LEVEL_CPUSET, CPU_WHICH_PID, tp, &tset) ? errno : 0;
    int e4 = cpuset_getid(CPU_LEVEL_ROOT, CPU_WHICH_PID, tp, &trset) ? errno : 0;
    uint64_t tauth = kernel_get_ucred_authid(tp);
    printf("TITLE pid %d: mask %#06llx (e %d) root mask %#06llx (e %d) set %d (e %d) root set %d (e %d) authid %#llx uid %d\n", tp,
        (unsigned long long)tm, e1, (unsigned long long)troot, e2, tset, e3, trset, e4, (unsigned long long)tauth, kernel_get_ucred_uid(tp));
    struct rtprio rp; rtprio_thread(RTP_LOOKUP, 0, &rp);
    printf("SELF rtprio %d/%d\n", rp.type, rp.prio);
    state("start");
    runTest("start");

    /* A */
    int r = kernel_set_ucred_uid(getpid(), 0); kernel_set_ucred_ruid(getpid(), 0); kernel_set_ucred_svuid(getpid(), 0);
    printf("A uid 0: r %d\n", r);
    printf("A widen 0x1fff: errno %d\n", setMask(CPU_WHICH_PID, -1, 0x1fff));
    state("A 0x1fff");
    runTest("A 0x1fff");
    printf("A widen 0xffff: errno %d\n", setMask(CPU_WHICH_PID, -1, 0xffff));
    state("A 0xffff");
    runTest("A 0xffff");

    /* B */
    int eb = tset >= 0 ? (cpuset_setid(CPU_WHICH_PID, -1, tset) ? errno : 0) : -1;
    printf("B cpuset_setid(%d): errno %d\n", tset, eb);
    printf("B widen 0x1fff: errno %d\n", setMask(CPU_WHICH_PID, -1, 0x1fff));
    state("B title set");
    runTest("B title set");

    /* C */
    uint64_t own = kernel_get_ucred_authid(getpid());
    printf("C authid %#llx -> %#llx: r %d\n", (unsigned long long)own, (unsigned long long)tauth, kernel_set_ucred_authid(getpid(), tauth));
    printf("C widen 0x1fff: errno %d\n", setMask(CPU_WHICH_PID, -1, 0x1fff));
    state("C title authid");
    runTest("C title authid");
    kernel_set_ucred_authid(getpid(), own);
    printf("UNLOCK done\n");
    return 0;
}
