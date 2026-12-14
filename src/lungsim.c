/*
 * lungsim - the "physical world": a single-compartment lung on a ventilator
 * circuit, integrated at 1 kHz.
 *
 *   valve = 1  -> airway connected to the gas supply (35 cmH2O)
 *   valve = 0  -> airway connected to the exhale port held at PEEP (5 cmH2O)
 *
 *   dV/dt = v (Ps - P)/R  -  (1 - v)(P - Pexh)/R  -  leak
 *   P     = V / C
 *
 * With C = 40 ml/cmH2O and R = 8 cmH2O/(L/s) the time constant is 0.32 s and
 * a 20/5 cmH2O breath moves ~600 ml, a plausible adult tidal volume.
 *
 * This process stands in for hardware. It is not part of the supervised
 * software and is never restarted: the patient does not reboot.
 */
#include <stdio.h>
#include <time.h>
#include <sys/mman.h>

#include "lifeline.h"

#define C_ML_PER_CMH2O 40.0
#define R_CMH2O_PER_ML_S 0.008
#define P_SUPPLY 35.0
#define P_EXHALE 5.0

int main(void)
{
    ll_shm_t *s = ll_shm_attach();
    if (!s)
        return 1;
    ll_set_prio(LL_PRIO_PLANT);
    mlockall(MCL_CURRENT | MCL_FUTURE);

    double V = P_EXHALE * C_ML_PER_CMH2O;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    uint64_t last = ll_now_ns();

    printf("lungsim: C=%.0f ml/cmH2O R=%.3f cmH2O/(ml/s) supply=%.0f PEEP=%.0f\n",
           C_ML_PER_CMH2O, R_CMH2O_PER_ML_S, P_SUPPLY, P_EXHALE);
    fflush(stdout);

    for (;;) {
        next.tv_nsec += 1000000;
        if (next.tv_nsec >= 1000000000) {
            next.tv_nsec -= 1000000000;
            next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);

        uint64_t now = ll_now_ns();
        double dt = (double)(now - last) / 1e9;
        last = now;
        if (dt > 0.01)
            dt = 0.01;

        double v = s->valve_cmd;
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        double P = V / C_ML_PER_CMH2O;
        double q_in = v * (P_SUPPLY - P) / R_CMH2O_PER_ML_S;
        double q_out = (1.0 - v) * (P - P_EXHALE) / R_CMH2O_PER_ML_S;
        if (q_in < 0) q_in = 0;
        if (q_out < 0) q_out = 0;
        double leak = (P > 0.5) ? s->leak_ml_s : 0.0;

        V += (q_in - q_out - leak) * dt;
        if (V < 0)
            V = 0;
        s->lung_pressure = (float)(V / C_ML_PER_CMH2O);
        s->lung_volume_ml = (float)(V - P_EXHALE * C_ML_PER_CMH2O);
    }
}
