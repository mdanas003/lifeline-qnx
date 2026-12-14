/*
 * Lifeline - shared helpers.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>

#include "lifeline.h"

static ll_shm_t *map_fd(int fd)
{
    void *p = mmap(NULL, sizeof(ll_shm_t), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        perror("lifeline: mmap");
        return NULL;
    }
    return (ll_shm_t *)p;
}

ll_shm_t *ll_shm_create(void)
{
    shm_unlink(LL_SHM_NAME);
    int fd = shm_open(LL_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0666);
    if (fd == -1) {
        perror("lifeline: shm_open(create)");
        return NULL;
    }
    if (ftruncate(fd, sizeof(ll_shm_t)) == -1) {
        perror("lifeline: ftruncate");
        close(fd);
        return NULL;
    }
    ll_shm_t *s = map_fd(fd);
    if (!s)
        return NULL;
    memset(s, 0, sizeof(*s));
    s->version = LL_VERSION;
    s->boot_ns = ll_now_ns();
    s->jitter_min_ns = INT64_MAX;
    s->jitter_max_ns = INT64_MIN;
    s->sup_chid = -1;
    __atomic_store_n(&s->magic, LL_MAGIC, __ATOMIC_RELEASE);
    return s;
}

ll_shm_t *ll_shm_attach(void)
{
    for (int tries = 0; tries < 200; tries++) {
        int fd = shm_open(LL_SHM_NAME, O_RDWR, 0);
        if (fd != -1) {
            ll_shm_t *s = map_fd(fd);
            if (s && __atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == LL_MAGIC
                  && s->version == LL_VERSION)
                return s;
            if (s)
                munmap(s, sizeof(*s));
        }
        usleep(10000);
    }
    fprintf(stderr, "lifeline: shared memory %s not available "
                    "(is the supervisor running?)\n", LL_SHM_NAME);
    return NULL;
}

uint64_t ll_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int ll_set_prio(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != EOK)
        fprintf(stderr, "lifeline: cannot set SCHED_FIFO %d: %s\n",
                prio, strerror(rc));
    return rc;
}

/* Clients talk to the supervisor through a side-channel connection to the
 * channel it publishes in shared memory. The supervisor's channel is created
 * with _NTO_CHF_FIXED_PRIORITY so a low-priority sender (the advisor) can
 * never drag the supervisor's priority down. */
int ll_supervisor_connect(const ll_shm_t *s)
{
    for (int tries = 0; tries < 200; tries++) {
        if (s->sup_pid > 0 && s->sup_chid >= 0) {
            int coid = ConnectAttach(0, s->sup_pid, s->sup_chid,
                                     _NTO_SIDE_CHANNEL, 0);
            if (coid != -1)
                return coid;
        }
        usleep(10000);
    }
    perror("lifeline: ConnectAttach(supervisor)");
    return -1;
}

/* QNX timers expire on clock ticks. A 1 ms timer on a 999,847 ns tick would
 * alternate between one and two ticks, so we always run the loop at an exact
 * multiple of the real tick size, read with ClockPeriod(). */
int ll_round_to_tick(int period_ns)
{
    struct _clockperiod cp;
    if (ClockPeriod(CLOCK_REALTIME, NULL, &cp, 0) == -1 || cp.nsec == 0)
        return period_ns;
    long ticks = (period_ns + (long)cp.nsec / 2) / (long)cp.nsec;
    if (ticks < 1)
        ticks = 1;
    return (int)(ticks * (long)cp.nsec);
}

const char *ll_comp_name(int c)
{
    static const char *n[] = { "sensord", "controld", "advisor" };
    return (c >= 0 && c < LL_COMP_COUNT) ? n[c] : "?";
}

const char *ll_mode_name(int m)
{
    switch (m) {
    case LL_MODE_NORMAL:       return "CLOSED-LOOP";
    case LL_MODE_SENSOR_LOST:  return "SENSOR-LOST(open-loop)";
    case LL_MODE_SAFE_REQUEST: return "SAFE-REQUEST";
    }
    return "?";
}

const char *ll_anomaly_name(int k)
{
    switch (k) {
    case LL_AN_LEARNING: return "LEARNING";
    case LL_AN_NORMAL:   return "NORMAL";
    case LL_AN_SPIKES:   return "SENSOR SPIKES";
    case LL_AN_STUCK:    return "SENSOR STUCK";
    case LL_AN_DRIFT:    return "SENSOR DRIFT";
    case LL_AN_LEAK:     return "CIRCUIT LEAK";
    }
    return "?";
}

const char *ll_fault_name(int f)
{
    switch (f) {
    case LL_FAULT_NONE:   return "none";
    case LL_FAULT_STUCK:  return "stuck";
    case LL_FAULT_SPIKES: return "spikes";
    case LL_FAULT_DRIFT:  return "drift";
    case LL_FAULT_SLOW:   return "slow";
    }
    return "?";
}

const char *ll_state_name(int st)
{
    switch (st) {
    case LL_CS_STOPPED:    return "stopped";
    case LL_CS_RUNNING:    return "running";
    case LL_CS_RESTARTING: return "restarting";
    case LL_CS_HUNG:       return "HUNG";
    case LL_CS_STARVED:    return "starved";
    case LL_CS_FAILED:     return "FAILED";
    }
    return "?";
}
