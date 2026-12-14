/*
 * hog - CPU load generator: N busy threads at a chosen SCHED_FIFO priority.
 *
 *   hog [-n threads] [-p priority] [-s seconds]
 *
 * Examples
 *   hog -n 4 -p 9  -s 20   background load: starves the advisor (prio 8),
 *                           the system stays responsive
 *   hog -n 4 -p 59 -s 10   hostile load just below the control loop: the shell,
 *                           ssh and the dashboard freeze for 10 s, the control
 *                           loop (prio 60) and supervisor (62) do not care
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "lifeline.h"

static volatile int g_stop;
static int g_prio = LL_PRIO_HOG;

static void *spin(void *arg)
{
    (void)arg;
    ll_set_prio(g_prio);
    volatile uint64_t x = 0;
    while (!g_stop)
        x++;
    return NULL;
}

int main(int argc, char **argv)
{
    int n = 4, secs = 10, opt;
    while ((opt = getopt(argc, argv, "n:p:s:")) != -1) {
        switch (opt) {
        case 'n': n = atoi(optarg); break;
        case 'p': g_prio = atoi(optarg); break;
        case 's': secs = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: hog [-n threads] [-p prio] [-s seconds]\n");
            return 1;
        }
    }
    if (n < 1) n = 1;
    if (n > 64) n = 64;
    printf("hog: %d threads at SCHED_FIFO %d for %d s\n", n, g_prio, secs);
    fflush(stdout);

    /* The main thread sleeps above the hogs so it can stop them. */
    ll_set_prio(g_prio + 1 < 63 ? g_prio + 1 : 63);
    pthread_t t[64];
    for (int i = 0; i < n; i++)
        pthread_create(&t[i], NULL, spin, NULL);
    sleep((unsigned)secs);
    g_stop = 1;
    for (int i = 0; i < n; i++)
        pthread_join(t[i], NULL);
    printf("hog: done\n");
    return 0;
}
