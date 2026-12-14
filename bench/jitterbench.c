/*
 * jitterbench - portable periodic-wakeup latency benchmark (POSIX).
 *
 * The same source builds for QNX 8.0 (qcc) and for Linux (gcc), so the two
 * operating systems can be compared on identical code:
 *
 *   jitterbench [-p period_us] [-n samples] [-P prio] [-o hist.csv]
 *
 * Each cycle sleeps with clock_nanosleep(TIMER_ABSTIME) until the next period
 * boundary and records how late it actually woke up. Run it together with a
 * load generator (hog on QNX, stress-ng on Linux) for a meaningful number.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define BINS 2000   /* 1 us bins, last = overflow */

static uint64_t ns(const struct timespec *t)
{
    return (uint64_t)t->tv_sec * 1000000000ull + (uint64_t)t->tv_nsec;
}

int main(int argc, char **argv)
{
    long period_us = 1000, samples = 60000;
    int prio = 60, opt;
    const char *out = NULL;
    while ((opt = getopt(argc, argv, "p:n:P:o:")) != -1) {
        switch (opt) {
        case 'p': period_us = atol(optarg); break;
        case 'n': samples = atol(optarg); break;
        case 'P': prio = atoi(optarg); break;
        case 'o': out = optarg; break;
        default:
            fprintf(stderr, "usage: jitterbench [-p period_us] [-n samples] [-P prio] [-o hist.csv]\n");
            return 1;
        }
    }

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc)
        fprintf(stderr, "warning: SCHED_FIFO %d: %s (results will be worse)\n", prio, strerror(rc));
    if (mlockall(MCL_CURRENT | MCL_FUTURE))
        perror("warning: mlockall");

    static uint64_t hist[BINS];
    uint64_t maxl = 0, sum = 0, over_period = 0;
    struct timespec next, now;
    clock_gettime(CLOCK_MONOTONIC, &next);

    for (long i = 0; i < samples + 100; i++) {
        next.tv_nsec += period_us * 1000;
        while (next.tv_nsec >= 1000000000) {
            next.tv_nsec -= 1000000000;
            next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (i < 100)
            continue;                         /* warm-up */
        int64_t lat = (int64_t)(ns(&now) - ns(&next));
        if (lat < 0) lat = 0;
        uint64_t l = (uint64_t)lat;
        if (l > maxl) maxl = l;
        sum += l;
        if (l > (uint64_t)period_us * 1000) over_period++;
        uint64_t b = l / 1000;
        hist[b < BINS ? b : BINS - 1]++;
    }

    uint64_t acc = 0, p99 = 0, p999 = 0, p9999 = 0;
    for (int b = 0; b < BINS; b++) {
        acc += hist[b];
        if (!p99 && acc >= (uint64_t)(0.99 * samples)) p99 = (uint64_t)b + 1;
        if (!p999 && acc >= (uint64_t)(0.999 * samples)) p999 = (uint64_t)b + 1;
        if (!p9999 && acc >= (uint64_t)(0.9999 * samples)) p9999 = (uint64_t)b + 1;
    }

    struct utsname u;
    uname(&u);
    printf("os=%s release=%s machine=%s period_us=%ld samples=%ld prio=%d\n",
           u.sysname, u.release, u.machine, period_us, samples, prio);
    printf("wakeup latency us: mean=%.2f p99<=%llu p99.9<=%llu p99.99<=%llu max=%.1f  overruns=%llu\n",
           (double)sum / samples / 1000.0, (unsigned long long)p99, (unsigned long long)p999,
           (unsigned long long)p9999, maxl / 1000.0, (unsigned long long)over_period);

    if (out) {
        FILE *f = fopen(out, "w");
        if (!f) {
            perror(out);
            return 1;
        }
        fprintf(f, "os,%s\nlatency_us,count\n", u.sysname);
        for (int b = 0; b < BINS; b++)
            if (hist[b])
                fprintf(f, "%d,%llu\n", b, (unsigned long long)hist[b]);
        fclose(f);
    }
    return 0;
}
