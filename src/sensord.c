/*
 * sensord - airway pressure sensor driver, written as a QNX resource manager.
 *
 * It registers /dev/lifeline/pressure in the QNX pathname space. Clients use
 * ordinary POSIX calls:
 *
 *   cat /dev/lifeline/pressure            -> one human-readable sample
 *   devctl(fd, DCMD_LL_READ, ...)         -> binary sample (the control loop)
 *   devctl(fd, DCMD_LL_FAULT, ...)        -> fault injection (faultctl)
 *
 * Design points worth noticing:
 *
 *  - The driver is a normal, unprivileged-priority user process (prio 10).
 *    When the 60-priority control loop sends it a devctl(), QNX priority
 *    inheritance runs the driver at 60 for exactly that request. There is no
 *    priority inversion and no need to run the driver "hot".
 *
 *  - The channel is created WITHOUT _NTO_CHF_UNBLOCK. The control loop arms
 *    a kernel timeout (TimerTimeout) before each request; without the unblock
 *    flag the kernel releases the client the moment the deadline passes, even
 *    if this driver is stuck. A slow driver can not stall the control loop.
 *
 *  - It is a separate process. If it crashes, the supervisor restarts it and
 *    the control loop simply re-opens the path. The kernel and the other
 *    processes are untouched: that is the microkernel's fault isolation.
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "lifeline.h"

static ll_shm_t *g_shm;
static uint32_t g_seq;
static uint32_t g_fault = LL_FAULT_NONE;
static float g_param;
static float g_stuck_value;
static uint64_t g_fault_t0;
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;

static double urand(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (double)(g_rng >> 11) * (1.0 / 9007199254740992.0);
}

static double gauss(void)
{
    double u1 = urand(), u2 = urand();
    if (u1 < 1e-12)
        u1 = 1e-12;
    return sqrt(-2.0 * log(u1)) * cos(6.283185307179586 * u2);
}

static void take_reading(ll_reading_t *r)
{
    uint64_t now = ll_now_ns();
    double p = g_shm->lung_pressure + 0.05 * gauss();

    switch (g_fault) {
    case LL_FAULT_STUCK:
        p = g_stuck_value;
        break;
    case LL_FAULT_SPIKES:
        if (urand() < (g_param > 0 ? g_param : 0.02))
            p += (urand() < 0.5 ? -1.0 : 1.0) * (10.0 + 10.0 * urand());
        break;
    case LL_FAULT_DRIFT:
        p += (g_param != 0 ? g_param : 1.0) * (double)(now - g_fault_t0) / 1e9;
        break;
    case LL_FAULT_SLOW: {
        /* Simulate a sensor bus that takes too long. We sleep, not spin,
         * so the delay is visible only to whoever is waiting on us. */
        long us = g_param > 0 ? (long)g_param : 2000;
        struct timespec d = { us / 1000000, (us % 1000000) * 1000 };
        nanosleep(&d, NULL);
        break;
    }
    default:
        break;
    }

    memset(r, 0, sizeof(*r));
    r->t_ns = now;
    r->pressure = (float)p;
    r->seq = ++g_seq;
    r->fault = g_fault;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    char buf[128];
    int n = 0;
    if (ocb->offset == 0) {          /* one sample per open(): cat-friendly */
        ll_reading_t r;
        take_reading(&r);
        n = snprintf(buf, sizeof(buf), "%.2f cmH2O seq=%u fault=%s\n",
                     r.pressure, r.seq, ll_fault_name((int)r.fault));
        if (n > (int)msg->i.nbytes)
            n = (int)msg->i.nbytes;
        ocb->offset += n;
    }
    MsgReply(ctp->rcvid, n, buf, (size_t)n);
    return _RESMGR_NOREPLY;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT)
        return status;

    void *data = _DEVCTL_DATA(msg->i);
    int nbytes = 0;

    switch (msg->i.dcmd) {
    case DCMD_LL_READ: {
        ll_reading_t r;
        take_reading(&r);
        memcpy(data, &r, sizeof(r));
        nbytes = sizeof(r);
        break;
    }
    case DCMD_LL_FAULT: {
        ll_fault_t f;
        if (msg->i.nbytes < sizeof(f))
            return EINVAL;
        memcpy(&f, data, sizeof(f));
        if (f.mode > LL_FAULT_SLOW)
            return EINVAL;
        g_fault = f.mode;
        g_param = f.param;
        g_fault_t0 = ll_now_ns();
        g_stuck_value = g_shm->lung_pressure;
        printf("sensord: fault -> %s (param %.3f)\n",
               ll_fault_name((int)g_fault), g_param);
        fflush(stdout);
        break;
    }
    default:
        return ENOSYS;
    }

    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.ret_val = 0;
    msg->o.nbytes = nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + nbytes);
}

int main(void)
{
    g_shm = ll_shm_attach();
    if (!g_shm)
        return 1;
    g_rng ^= ll_now_ns();
    ll_set_prio(LL_PRIO_SENSOR);

    /* Our own channel, deliberately without _NTO_CHF_UNBLOCK (see top). */
    int chid = ChannelCreate(_NTO_CHF_DISCONNECT);
    if (chid == -1) {
        perror("sensord: ChannelCreate");
        return 1;
    }
    dispatch_t *dpp = dispatch_create_channel(chid, 0);
    if (!dpp) {
        perror("sensord: dispatch_create_channel");
        return 1;
    }

    static resmgr_connect_funcs_t cfuncs;
    static resmgr_io_funcs_t iofuncs;
    static iofunc_attr_t attr;
    resmgr_attr_t rattr;

    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.read = io_read;
    iofuncs.devctl = io_devctl;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, LL_SENSOR_PATH, _FTYPE_ANY, 0,
                      &cfuncs, &iofuncs, &attr) == -1) {
        perror("sensord: resmgr_attach (run as root)");
        return 1;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) {
        perror("sensord: dispatch_context_alloc");
        return 1;
    }

    printf("sensord: %s ready (pid %d, base prio %d)\n",
           LL_SENSOR_PATH, getpid(), LL_PRIO_SENSOR);
    fflush(stdout);

    for (;;) {
        dispatch_context_t *n = dispatch_block(ctp);
        if (n == NULL) {
            if (errno == EINTR)
                continue;
            perror("sensord: dispatch_block");
            return 1;
        }
        ctp = n;
        dispatch_handler(ctp);
    }
}
