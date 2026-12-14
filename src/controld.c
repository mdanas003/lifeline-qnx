/*
 * controld - the hard real-time control loop.
 *
 * Every period (default 1 ms) a QNX timer delivers a pulse to our private
 * channel. On each pulse we:
 *
 *   1. timestamp the wake-up with ClockCycles() and record the jitter,
 *   2. read the pressure sensor through the resource manager (devctl), with a
 *      kernel-enforced deadline (TimerTimeout) so a slow driver cannot stall us,
 *   3. run a pressure-control law (feed-forward + PI) for the breath pattern,
 *   4. command the valve, unless the supervisor has taken over (safe state),
 *   5. publish telemetry, and every 5 cycles send a heartbeat pulse.
 *
 * If the sensor disappears (driver crashed) we do not stop breathing: we
 * replay the valve profile learned from the last good breaths (open loop)
 * while re-opening the device every 20 ms. After 2 s without a sensor we ask
 * the supervisor for the safe state.
 *
 * Options:
 *   -p <us>   loop period in microseconds (default 1000, rounded to the tick)
 *   -t <us>   sensor deadline in microseconds (default 300)
 *   -k <ns>   try to set the system tick (ClockPeriod) first, needs root
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "lifeline.h"

/* Breath pattern: pressure-controlled ventilation, 15 breaths/min, I:E 1:2 */
#define BREATH_NS     4000000000ull
#define INSP_NS       1333000000ull
#define RAMP_NS        100000000ull
#define P_INSP        20.0f
#define PEEP           5.0f
#define LEARN_BINS    400            /* 10 ms bins over one breath */

static float setpoint_at(uint64_t t_in_breath, float *phase)
{
    *phase = (float)t_in_breath / (float)BREATH_NS;
    if (t_in_breath < RAMP_NS)
        return PEEP + (P_INSP - PEEP) * (float)t_in_breath / (float)RAMP_NS;
    if (t_in_breath < INSP_NS)
        return P_INSP;
    if (t_in_breath < INSP_NS + RAMP_NS)
        return P_INSP - (P_INSP - PEEP) * (float)(t_in_breath - INSP_NS) / (float)RAMP_NS;
    return PEEP;
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int open_sensor(void)
{
    return open(LL_SENSOR_PATH, O_RDWR);
}

int main(int argc, char **argv)
{
    int period_us = 1000, deadline_us = 300, tick_ns = 0, opt;
    while ((opt = getopt(argc, argv, "p:t:k:")) != -1) {
        switch (opt) {
        case 'p': period_us = atoi(optarg); break;
        case 't': deadline_us = atoi(optarg); break;
        case 'k': tick_ns = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: controld [-p period_us] [-t sensor_deadline_us] [-k tick_ns]\n");
            return 1;
        }
    }

    ll_shm_t *s = ll_shm_attach();
    if (!s)
        return 1;

    ll_set_prio(LL_PRIO_CONTROL);
    if (mlockall(MCL_CURRENT | MCL_FUTURE) == -1)
        perror("controld: mlockall");

    if (tick_ns > 0) {
        struct _clockperiod cp = { (unsigned long)tick_ns, 0 };
        if (ClockPeriod(CLOCK_REALTIME, &cp, NULL, 0) == -1)
            perror("controld: ClockPeriod (needs root)");
    }

    int period_ns = ll_round_to_tick(period_us * 1000);
    uint64_t sensor_deadline_ns = (uint64_t)deadline_us * 1000ull;

    int sup_coid = ll_supervisor_connect(s);
    if (sup_coid == -1)
        return 1;

    /* Private channel + side-channel connection for our own timer pulses. */
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1) {
        perror("controld: channel");
        return 1;
    }

    /* The pulse carries priority LL_PRIO_CONTROL: when it arrives, the
     * receiving thread runs at exactly that priority. */
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, LL_PRIO_CONTROL, LL_PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        perror("controld: timer_create");
        return 1;
    }

    const double ns_per_cycle = 1e9 / (double)SYSPAGE_ENTRY(qtime)->cycles_per_sec;

    float learned_valve[LEARN_BINS];
    for (int i = 0; i < LEARN_BINS; i++)
        learned_valve[i] = -1.0f;

    int fd = open_sensor();
    float integ = 0.0f, last_p = PEEP;
    uint64_t prev_cyc = 0, warmup = 20, beat = 0, lost_since = 0;
    uint32_t mode = LL_MODE_NORMAL, last_mode = 0xff;
    uint64_t t0 = ll_now_ns();

    s->period_ns = (uint32_t)period_ns;
    printf("controld: period %d ns (tick-aligned), sensor deadline %llu us, pid %d\n",
           period_ns, (unsigned long long)deadline_us, getpid());
    fflush(stdout);

    struct itimerspec its;
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = period_ns;
    its.it_interval = its.it_value;
    if (timer_settime(tid, 0, &its, NULL) == -1) {
        perror("controld: timer_settime");
        return 1;
    }

    for (;;) {
        struct _pulse pulse;
        if (MsgReceivePulse(chid, &pulse, sizeof(pulse), NULL) == -1)
            continue;
        if (pulse.code != LL_PULSE_TICK)
            continue;

        /* ---- 1. timing ------------------------------------------------- */
        uint64_t cyc = ClockCycles();
        int32_t jitter = 0;
        if (prev_cyc) {
            int64_t interval = (int64_t)((double)(cyc - prev_cyc) * ns_per_cycle);
            jitter = (int32_t)(interval - period_ns);
        }
        prev_cyc = cyc;

        if (s->stats_reset) {
            s->jitter_min_ns = INT64_MAX;
            s->jitter_max_ns = INT64_MIN;
            s->jitter_abs_sum_ns = 0;
            s->jitter_count = 0;
            s->deadline_misses = 0;
            s->exec_max_ns = 0;
            memset((void *)s->hist, 0, sizeof(s->hist));
            s->stats_reset = 0;
            warmup = 5;
        }
        if (warmup) {
            warmup--;
        } else {
            uint32_t a = (uint32_t)(jitter < 0 ? -jitter : jitter);
            if (jitter < s->jitter_min_ns) s->jitter_min_ns = jitter;
            if (jitter > s->jitter_max_ns) s->jitter_max_ns = jitter;
            s->jitter_abs_sum_ns += a;
            s->jitter_count++;
            uint32_t bin = a / 1000u;
            s->hist[bin < LL_HIST_BINS ? bin : LL_HIST_BINS - 1]++;
        }

        uint64_t now = ll_now_ns();
        float phase;
        uint64_t tb = (now - t0) % BREATH_NS;
        float sp = setpoint_at(tb, &phase);
        int lbin = (int)(phase * LEARN_BINS);
        if (lbin >= LEARN_BINS) lbin = LEARN_BINS - 1;

        /* ---- 2. sensor, with a kernel-enforced deadline ----------------- */
        uint32_t flags = 0;
        float p = last_p;
        if (fd == -1 && (s->cycles % 20) == 0)
            fd = open_sensor();
        if (fd != -1) {
            ll_reading_t r;
            uint64_t to = sensor_deadline_ns;
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                         NULL, &to, NULL);
            int rc = devctl(fd, DCMD_LL_READ, &r, sizeof(r), NULL);
            if (rc == EOK) {
                p = r.pressure;
                flags |= LL_SF_SENSOR_OK;
                lost_since = 0;
            } else if (rc == ETIMEDOUT) {
                flags |= LL_SF_TIMEOUT;
                s->sensor_timeouts++;
            } else {
                /* driver gone: drop the connection, retry later */
                close(fd);
                fd = -1;
                s->sensor_errors++;
            }
        }
        if (fd == -1 && lost_since == 0)
            lost_since = now;

        /* ---- 3. control law ------------------------------------------- */
        const float dt = (float)period_ns / 1e9f;
        float ff = clampf((sp - PEEP) / 30.0f, 0.0f, 1.0f);
        float u;
        if (flags & LL_SF_SENSOR_OK) {
            float e = sp - p;
            integ = clampf(integ + e * dt, -0.4f, 0.4f);
            u = clampf(ff + 0.06f * e + 0.6f * integ, 0.0f, 1.0f);
            float *lv = &learned_valve[lbin];
            *lv = (*lv < 0) ? u : *lv + 0.1f * (u - *lv);
            last_p = p;
            mode = LL_MODE_NORMAL;
        } else if (flags & LL_SF_TIMEOUT) {
            /* one late sample: hold the previous command (ride through) */
            u = s->valve_cmd;
        } else {
            /* no sensor: open-loop replay of the learned breath */
            u = learned_valve[lbin] >= 0 ? learned_valve[lbin] : ff;
            flags |= LL_SF_OPEN_LOOP;
            mode = (now - lost_since > 2000000000ull) ? LL_MODE_SAFE_REQUEST
                                                       : LL_MODE_SENSOR_LOST;
        }

        /* ---- 4. actuate (only if the supervisor has not taken over) ----- */
        if (s->safe_state) {
            flags |= LL_SF_SAFE;
            integ = 0.0f;
        } else {
            s->valve_cmd = u;
        }

        /* ---- 5. telemetry + heartbeat --------------------------------- */
        uint32_t exec = (uint32_t)((double)(ClockCycles() - cyc) * ns_per_cycle);
        if (exec > s->exec_max_ns)
            s->exec_max_ns = exec;
        if (exec + (jitter > 0 ? (uint32_t)jitter : 0u) > (uint32_t)period_ns)
            s->deadline_misses++;

        uint64_t seq = s->sample_seq;
        ll_sample_t *smp = &s->ring[seq & (LL_RING - 1)];
        smp->t_ns = now;
        smp->p_meas = p;
        smp->p_true = s->lung_pressure;
        smp->setpoint = sp;
        smp->valve = s->valve_cmd;
        smp->phase = phase;
        smp->jitter_ns = jitter;
        smp->exec_ns = exec;
        smp->flags = flags;
        __atomic_store_n(&s->sample_seq, seq + 1, __ATOMIC_RELEASE);
        s->cycles++;
        s->ctrl_mode = mode;

        if (++beat >= 5 || mode != last_mode) {
            beat = 0;
            last_mode = mode;
            MsgSendPulse(sup_coid, LL_PRIO_SUPERVISOR, LL_PULSE_HEARTBEAT,
                         LL_HB_VALUE(LL_COMP_CONTROLD, mode));
        }
    }
}
