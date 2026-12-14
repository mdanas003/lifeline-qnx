/*
 * faultctl - inject faults into a running Lifeline system.
 *
 *   faultctl sensor none|stuck|spikes|drift|slow [param]
 *       stuck            sensor freezes at the current value
 *       spikes [p]       fraction p of samples get +-10..20 cmH2O (default 0.02)
 *       drift  [r]       offset grows r cmH2O per second (default 1.0)
 *       slow   [us]      driver delays each reply by us microseconds (default 2000)
 *   faultctl leak <ml/s>          open a leak in the breathing circuit (0 = close)
 *   faultctl kill sensord|controld|advisor     SIGKILL the component
 *   faultctl hang controld        SIGSTOP the control loop (simulates a hang)
 *   faultctl reset-stats          clear jitter statistics
 *   faultctl status               one-line status
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lifeline.h"

static int comp_by_name(const char *n)
{
    for (int c = 0; c < LL_COMP_COUNT; c++)
        if (strcmp(n, ll_comp_name(c)) == 0)
            return c;
    return -1;
}

static int usage(void)
{
    fprintf(stderr,
        "usage: faultctl sensor none|stuck|spikes|drift|slow [param]\n"
        "       faultctl leak <ml/s>\n"
        "       faultctl kill sensord|controld|advisor\n"
        "       faultctl hang controld\n"
        "       faultctl reset-stats | status\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return usage();
    ll_shm_t *s = ll_shm_attach();
    if (!s)
        return 1;

    if (strcmp(argv[1], "sensor") == 0 && argc >= 3) {
        static const char *names[] = { "none", "stuck", "spikes", "drift", "slow" };
        ll_fault_t f = { 0, 0.0f };
        int found = 0;
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
            if (strcmp(argv[2], names[i]) == 0) {
                f.mode = i;
                found = 1;
            }
        if (!found)
            return usage();
        if (argc >= 4)
            f.param = (float)atof(argv[3]);
        int fd = open(LL_SENSOR_PATH, O_RDWR);
        if (fd == -1) {
            perror("faultctl: open " LL_SENSOR_PATH);
            return 1;
        }
        int rc = devctl(fd, DCMD_LL_FAULT, &f, sizeof(f), NULL);
        close(fd);
        if (rc != EOK) {
            fprintf(stderr, "faultctl: devctl: %s\n", strerror(rc));
            return 1;
        }
        printf("sensor fault -> %s\n", argv[2]);
        return 0;
    }
    if (strcmp(argv[1], "leak") == 0 && argc >= 3) {
        s->leak_ml_s = (float)atof(argv[2]);
        printf("circuit leak -> %.0f ml/s\n", s->leak_ml_s);
        return 0;
    }
    if ((strcmp(argv[1], "kill") == 0 || strcmp(argv[1], "hang") == 0) && argc >= 3) {
        int c = comp_by_name(argv[2]);
        if (c < 0)
            return usage();
        pid_t pid = s->comp[c].pid;
        if (pid <= 0) {
            fprintf(stderr, "faultctl: %s is not running\n", argv[2]);
            return 1;
        }
        int sig = argv[1][0] == 'k' ? SIGKILL : SIGSTOP;
        if (kill(pid, sig) == -1) {
            perror("faultctl: kill");
            return 1;
        }
        printf("%s %s (pid %d)\n", sig == SIGKILL ? "killed" : "stopped", argv[2], pid);
        return 0;
    }
    if (strcmp(argv[1], "reset-stats") == 0) {
        s->stats_reset = 1;
        printf("statistics reset requested\n");
        return 0;
    }
    if (strcmp(argv[1], "status") == 0) {
        uint64_t n = s->jitter_count;
        printf("safe=%u mode=%s advisor=%s cycles=%llu misses=%llu jitter[min %+.1f max %+.1f mean|j| %.2f] us\n",
               s->safe_state, ll_mode_name((int)s->ctrl_mode), ll_anomaly_name((int)s->an_kind),
               (unsigned long long)s->cycles, (unsigned long long)s->deadline_misses,
               n ? s->jitter_min_ns / 1000.0 : 0.0, n ? s->jitter_max_ns / 1000.0 : 0.0,
               n ? (double)s->jitter_abs_sum_ns / (double)n / 1000.0 : 0.0);
        return 0;
    }
    return usage();
}
