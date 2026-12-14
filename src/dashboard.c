/*
 * dashboard - live terminal view of the whole system (reads shared memory).
 *
 *   dashboard            refresh 5x per second
 *   dashboard -1         print one frame and exit (for logs / CI)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lifeline.h"

#define W 72                 /* chart width (columns)          */
#define H 12                 /* chart height (rows)            */
#define CHART_S 8.0          /* seconds of history in the chart */
#define PMAX 36.0

#define RST  "\033[0m"
#define BOLD "\033[1m"
#define RED  "\033[31m"
#define GRN  "\033[32m"
#define YEL  "\033[33m"
#define CYN  "\033[36m"
#define DIM  "\033[2m"

static uint64_t percentile(const ll_shm_t *s, double q, uint64_t total)
{
    uint64_t want = (uint64_t)(q * (double)total), acc = 0;
    for (int b = 0; b < LL_HIST_BINS; b++) {
        acc += s->hist[b];
        if (acc >= want && acc > 0)
            return (uint64_t)b;
    }
    return LL_HIST_BINS - 1;
}

static void frame(const ll_shm_t *s)
{
    uint64_t now = ll_now_ns();
    printf("\033[H\033[2J");
    printf(BOLD "LIFELINE" RST "  mixed-criticality ventilator supervisor on " BOLD "QNX 8.0" RST
           DIM "   (simulation - not a medical device)" RST "   up %.1f s\n",
           (double)(now - s->boot_ns) / 1e9);

    if (s->safe_state)
        printf(RED BOLD " SAFE STATE " RST RED " supervisor owns the valve - backup ventilation" RST "\n");
    else
        printf(GRN BOLD " NORMAL " RST GRN " control loop owns the valve (%s)" RST "\n",
               ll_mode_name((int)s->ctrl_mode));

    const char *ac = s->an_kind == LL_AN_NORMAL ? GRN : s->an_kind == LL_AN_LEARNING ? CYN : RED;
    printf(" advisor: %s%s" RST "  score %.2f  samples %llu   airway %.1f cmH2O  tidal %.0f ml  leak %.0f ml/s\n",
           ac, ll_anomaly_name((int)s->an_kind), s->an_score,
           (unsigned long long)s->an_samples, s->lung_pressure, s->lung_volume_ml, s->leak_ml_s);

    /* ---- components ---------------------------------------------------- */
    printf("\n " BOLD "%-10s %7s  %-10s %8s %12s" RST "\n", "component", "pid", "state", "restarts", "last beat");
    for (int c = 0; c < LL_COMP_COUNT; c++) {
        const ll_comp_t *k = &s->comp[c];
        const char *col = k->state == LL_CS_RUNNING ? GRN : k->state == LL_CS_STARVED ? YEL : RED;
        char beat[32] = "-";
        if (k->last_beat_ns && now > k->last_beat_ns)
            snprintf(beat, sizeof(beat), "%.1f ms", (double)(now - k->last_beat_ns) / 1e6);
        if (c == LL_COMP_SENSORD)
            snprintf(beat, sizeof(beat), "n/a");
        printf(" %-10s %7d  %s%-10s" RST " %8u %12s\n", ll_comp_name(c), (int)k->pid,
               col, ll_state_name((int)k->state), k->restarts, beat);
    }

    /* ---- timing -------------------------------------------------------- */
    uint64_t n = s->jitter_count;
    printf("\n " BOLD "control loop" RST "  period %u us   cycles %llu   misses %s%llu" RST
           "   sensor timeouts %llu   sensor errors %llu\n",
           s->period_ns / 1000, (unsigned long long)s->cycles,
           s->deadline_misses ? RED : GRN, (unsigned long long)s->deadline_misses,
           (unsigned long long)s->sensor_timeouts, (unsigned long long)s->sensor_errors);
    if (n) {
        printf(" jitter: min %+.1f us  max %+.1f us  mean|j| %.2f us  p99 %llu us  p99.99 %llu us  "
               "exec max %.1f us\n",
               s->jitter_min_ns / 1000.0, s->jitter_max_ns / 1000.0,
               (double)s->jitter_abs_sum_ns / (double)n / 1000.0,
               (unsigned long long)percentile(s, 0.99, n),
               (unsigned long long)percentile(s, 0.9999, n), s->exec_max_ns / 1000.0);
    }

    /* ---- pressure chart ------------------------------------------------ */
    char grid[H][W + 1];
    for (int r = 0; r < H; r++) {
        memset(grid[r], ' ', W);
        grid[r][W] = 0;
    }
    uint64_t seq = __atomic_load_n(&s->sample_seq, __ATOMIC_ACQUIRE);
    uint32_t per = s->period_ns ? s->period_ns : 1000000;
    uint64_t span = (uint64_t)(CHART_S * 1e9 / per);
    if (span > LL_RING - 1)
        span = LL_RING - 1;
    if (seq > span) {
        for (int col = 0; col < W; col++) {
            uint64_t i = seq - span + (span * (uint64_t)col) / W;
            const ll_sample_t *x = &s->ring[i & (LL_RING - 1)];
            int rs = H - 1 - (int)(x->setpoint / PMAX * (H - 1) + 0.5);
            int rt = H - 1 - (int)(x->p_true / PMAX * (H - 1) + 0.5);
            int rm = H - 1 - (int)(x->p_meas / PMAX * (H - 1) + 0.5);
            if (rs >= 0 && rs < H) grid[rs][col] = '-';
            if (rt >= 0 && rt < H) grid[rt][col] = (x->flags & LL_SF_SAFE) ? '!' : '#';
            if (rm >= 0 && rm < H && rm != rt) grid[rm][col] = 'o';
        }
    }
    printf("\n " BOLD "airway pressure, last %.0f s" RST DIM "   # true  o sensor  - setpoint  ! safe-state" RST "\n", CHART_S);
    for (int r = 0; r < H; r++) {
        double v = PMAX * (double)(H - 1 - r) / (H - 1);
        printf(" %4.0f |", v);
        for (int c = 0; c < W; c++) {
            char ch = grid[r][c];
            if (ch == '#') printf(GRN "#" RST);
            else if (ch == '!') printf(RED "!" RST);
            else if (ch == 'o') printf(YEL "o" RST);
            else if (ch == '-') printf(DIM "-" RST);
            else putchar(' ');
        }
        putchar('\n');
    }

    /* ---- jitter histogram (log scale) ---------------------------------- */
    printf("\n " BOLD "|jitter| histogram" RST DIM " (count per us bin, log scale)" RST "\n");
    int last_nz = 0;
    for (int b = 0; b < LL_HIST_BINS; b++)
        if (s->hist[b]) last_nz = b;
    int shown = 0;
    for (int b = 0; b <= last_nz && shown < 8; b++) {
        if (!s->hist[b])
            continue;
        int len = 0;
        for (uint64_t v = s->hist[b]; v; v /= 2) len++;
        printf(" %3d%s us %10llu ", b, b == LL_HIST_BINS - 1 ? "+" : " ", (unsigned long long)s->hist[b]);
        for (int i = 0; i < len * 2 && i < 50; i++) putchar('=');
        putchar('\n');
        shown++;
    }

    /* ---- events --------------------------------------------------------- */
    printf("\n " BOLD "events" RST "\n");
    uint64_t es = __atomic_load_n(&s->event_seq, __ATOMIC_ACQUIRE);
    uint64_t from = es > 8 ? es - 8 : 0;
    for (uint64_t i = from; i < es; i++) {
        const ll_event_t *e = &s->events[i % LL_EVENTS];
        const char *col = e->level == 2 ? RED : e->level == 1 ? YEL : "";
        printf(" %8.3f %s%.*s" RST "\n", (double)(e->t_ns - s->boot_ns) / 1e9, col,
               LL_EVENT_LEN, e->text);
    }
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int once = argc > 1 && strcmp(argv[1], "-1") == 0;
    ll_shm_t *s = ll_shm_attach();
    if (!s)
        return 1;
    ll_set_prio(LL_PRIO_DASHBOARD);
    for (;;) {
        frame(s);
        if (once)
            return 0;
        usleep(200000);
    }
}
