/*
 * advisor - on-device anomaly detection, deliberately at the LOWEST priority.
 *
 * It learns what this patient's normal breath looks like (a per-phase
 * template of measured pressure and of the valve effort the controller needs
 * to produce it), then scores every new sample against that template:
 *
 *   SENSOR SPIKES  - isolated large residuals (EMI, loose connector)
 *   SENSOR STUCK   - the signal has stopped moving while the setpoint moves
 *   SENSOR DRIFT   - slow, persistent residual offset (calibration drift)
 *   CIRCUIT LEAK   - pressure looks normal, but the controller needs much more
 *                    valve effort than the learned breath to get there. A
 *                    threshold alarm on pressure alone can not see this.
 *
 * It only *advises*: findings go to the supervisor as messages, which logs
 * and raises them. It never touches the actuator. Because it runs below the
 * control loop and below any load, it can be starved or killed and the
 * patient-facing part of the system does not notice. That separation is what
 * lets you put a learning component next to a hard real-time loop.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>

#include "lifeline.h"

#define BINS            200          /* 20 ms phase bins over one breath  */
#define LEARN_BREATHS   3
#define STUCK_WINDOW    400          /* samples                            */

static float tp[BINS], tv[BINS];     /* template: pressure, valve          */
static uint32_t tn[BINS];

int main(void)
{
    ll_shm_t *s = ll_shm_attach();
    if (!s)
        return 1;
    ll_set_prio(LL_PRIO_ADVISOR);
    int sup = ll_supervisor_connect(s);
    if (sup == -1)
        return 1;

    uint64_t last = s->sample_seq, processed = 0, last_beat = 0;
    double rp_mean = 0, v_mean = 0;               /* EWMA residuals          */
    double spike_rate = 0;                        /* EWMA of spike indicator */
    float win[STUCK_WINDOW];
    int win_n = 0, win_i = 0;
    uint32_t kind = LL_AN_LEARNING, reported = 0xffffffffu;
    uint64_t candidate_since = 0;
    uint32_t candidate = LL_AN_NORMAL;

    /* samples that land in one 20 ms bin per breath, at the loop period */
    while (s->period_ns == 0)
        usleep(10000);
    uint32_t learn_n = LEARN_BREATHS * (20000000u / s->period_ns);
    if (learn_n < LEARN_BREATHS)
        learn_n = LEARN_BREATHS;

    printf("advisor: learning the patient's breath (%d breaths), prio %d\n",
           LEARN_BREATHS, LL_PRIO_ADVISOR);
    fflush(stdout);

    for (;;) {
        usleep(20000);                            /* 50 Hz, best effort      */
        uint64_t now = ll_now_ns();
        uint64_t cur = __atomic_load_n(&s->sample_seq, __ATOMIC_ACQUIRE);
        if (cur - last > LL_RING / 2)
            last = cur - LL_RING / 2;             /* we fell behind: skip    */

        for (; last < cur; last++) {
            const ll_sample_t *x = &s->ring[last & (LL_RING - 1)];
            if (!(x->flags & LL_SF_SENSOR_OK) || (x->flags & LL_SF_SAFE))
                continue;                         /* nothing to learn from   */
            int b = (int)(x->phase * BINS);
            if (b < 0 || b >= BINS)
                continue;
            processed++;

            /* stuck detector: variance of a sliding window */
            win[win_i] = x->p_meas;
            win_i = (win_i + 1) % STUCK_WINDOW;
            if (win_n < STUCK_WINDOW)
                win_n++;

            if (tn[b] < learn_n) {
                /* learning phase for this bin */
                tn[b]++;
                tp[b] += (x->p_meas - tp[b]) / (float)tn[b];
                tv[b] += (x->valve - tv[b]) / (float)tn[b];
                continue;
            }

            double rp = x->p_meas - tp[b];
            double rv = x->valve - tv[b];
            rp_mean += 0.002 * (rp - rp_mean);
            v_mean += 0.002 * (rv - v_mean);
            spike_rate += 0.005 * ((fabs(rp) > 5.0 ? 1.0 : 0.0) - spike_rate);

            /* slow adaptation of the template while things look normal */
            if (kind == LL_AN_NORMAL) {
                tp[b] += 0.01f * (float)rp;
                tv[b] += 0.01f * (float)rv;
            }
        }

        int learned = 1;
        for (int b = 0; b < BINS; b++)
            if (tn[b] < learn_n) {
                learned = 0;
                break;
            }

        /* ---- scoring ---------------------------------------------------- */
        double var = 0;
        if (win_n == STUCK_WINDOW) {
            double m = 0;
            for (int i = 0; i < STUCK_WINDOW; i++) m += win[i];
            m /= STUCK_WINDOW;
            for (int i = 0; i < STUCK_WINDOW; i++) var += (win[i] - m) * (win[i] - m);
            var /= STUCK_WINDOW;
        }
        double s_spike = spike_rate / 0.01;           /* >1% of samples       */
        double s_stuck = (win_n == STUCK_WINDOW) ? 1e-5 / (var + 1e-9) : 0;
        double s_drift = fabs(rp_mean) / 1.5;          /* 1.5 cmH2O offset     */
        double s_leak = (fabs(rp_mean) < 1.0) ? v_mean / 0.04 : 0; /* +4% valve */

        uint32_t verdict = LL_AN_NORMAL;
        double score = 0;
        if (!learned) {
            verdict = LL_AN_LEARNING;
        } else {
            score = s_spike; verdict = LL_AN_SPIKES;
            if (s_stuck > score) { score = s_stuck; verdict = LL_AN_STUCK; }
            if (s_drift > score) { score = s_drift; verdict = LL_AN_DRIFT; }
            if (s_leak > score)  { score = s_leak;  verdict = LL_AN_LEAK; }
            if (score < 1.0)
                verdict = LL_AN_NORMAL;
        }

        /* debounce: a verdict must hold for 300 ms before we report it */
        if (verdict != candidate) {
            candidate = verdict;
            candidate_since = now;
        } else if (now - candidate_since > 300000000ull) {
            kind = candidate;
        }

        s->an_kind = kind;
        s->an_score = (float)score;
        s->an_confidence = (float)(score > 3.0 ? 1.0 : score / 3.0);
        s->an_samples = processed;
        s->an_last_ns = now;

        if (kind != reported) {
            ll_advisory_msg_t m;
            memset(&m, 0, sizeof(m));
            m.type = LL_MSG_ADVISORY;
            m.kind = (uint16_t)kind;
            m.score = (float)score;
            switch (kind) {
            case LL_AN_NORMAL:
                snprintf(m.text, sizeof(m.text), "breath matches learned template");
                break;
            case LL_AN_SPIKES:
                snprintf(m.text, sizeof(m.text), "%.1f%% of samples are spikes; check sensor cable",
                         spike_rate * 100.0);
                break;
            case LL_AN_STUCK:
                snprintf(m.text, sizeof(m.text), "pressure signal frozen (var %.2g); replace sensor", var);
                break;
            case LL_AN_DRIFT:
                snprintf(m.text, sizeof(m.text), "offset %+.1f cmH2O vs learned breath; recalibrate", rp_mean);
                break;
            case LL_AN_LEAK:
                snprintf(m.text, sizeof(m.text), "valve effort +%.0f%% for same pressure; check circuit for leak",
                         v_mean * 100.0);
                break;
            default:
                snprintf(m.text, sizeof(m.text), "learning");
            }
            /* MsgSend: blocks until the supervisor has logged it */
            if (MsgSend(sup, &m, sizeof(m), NULL, 0) == 0)
                reported = kind;
        }

        if (now - last_beat > 100000000ull) {
            last_beat = now;
            MsgSendPulse(sup, LL_PRIO_ADVISOR, LL_PULSE_HEARTBEAT,
                         LL_HB_VALUE(LL_COMP_ADVISOR, 0));
        }
    }
}
