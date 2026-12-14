/*
 * supervisor - the safety supervisor. Highest-priority software in the system.
 *
 * It starts every component, watches them, and owns the actuator whenever
 * the system is not provably healthy.
 *
 *   - Liveness: controld must send a heartbeat pulse at least every 15 ms.
 *     If it stops (hung, starved, crashed), the supervisor takes the valve
 *     within one watchdog period (2 ms) and runs a minimal, fixed backup
 *     ventilation pattern, then kills and restarts controld.
 *   - Crashes: a waiter thread turns every child exit into a pulse; crashed
 *     components are restarted with exponential back-off. A component that
 *     keeps crashing is marked FAILED and the system stays in safe state.
 *   - Independent pressure limit: if airway pressure exceeds 30 cmH2O, the
 *     supervisor trips to safe state whatever the controller believes.
 *   - The advisor (anomaly detection) only sends advice. It is logged and
 *     raised as an alarm; it never moves the actuator. AI advises, the
 *     deterministic core decides.
 *
 * Its channel is created with _NTO_CHF_FIXED_PRIORITY, so messages from the
 * low-priority advisor never lower the supervisor's priority.
 */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/wait.h>

#include "lifeline.h"

extern char **environ;

#define CHECK_NS            2000000ull      /* watchdog period            */
#define CTRL_HB_TIMEOUT_NS  g_ctrl_hb_timeout_ns   /* default 15 ms, env LIFELINE_HB_MS */
#define ADV_HB_TIMEOUT_NS   2000000000ull   /* advisor considered starved */
#define HEALTHY_TO_EXIT_NS  500000000ull    /* stable time to leave safe  */
#define OVERPRESSURE        30.0f
#define TRIP_LATCH_NS       5000000000ull

enum { SAFE_NONE = 0, SAFE_CTRL_HANG, SAFE_CTRL_EXIT, SAFE_OVERPRESSURE,
       SAFE_CTRL_REQUEST, SAFE_GAVE_UP, SAFE_STARTUP };
static const char *safe_reason_name[] = {
    "-", "control loop hung", "control loop exited", "overpressure",
    "controller requested", "component failed permanently",
    "startup: waiting for a healthy control loop" };

static ll_shm_t *S;
static uint64_t g_ctrl_hb_timeout_ns = 15000000ull;
static int g_chid, g_self_coid;
static char g_bindir[PATH_MAX];
static slog2_buffer_t g_slog;
static int g_slog_ok;

static const char *g_prog[LL_COMP_COUNT] = { "sensord", "controld", "advisor" };
static char *g_ctrl_args[8];
static uint64_t g_restart_at[LL_COMP_COUNT];
static uint64_t g_backoff_ns[LL_COMP_COUNT];
static uint64_t g_crash_window_start[LL_COMP_COUNT];
static uint32_t g_crashes_in_window[LL_COMP_COUNT];
static uint64_t g_healthy_since;
static uint64_t g_trip_time;
static int g_hang_reported, g_starve_reported;

/* exit statuses handed over from the waiter thread */
static pthread_mutex_t g_exit_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct { pid_t pid; int status; } g_exits[32];

/* ------------------------------------------------------------------------ */
static void ev(int level, const char *fmt, ...)
{
    char text[LL_EVENT_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    uint64_t seq = S->event_seq;
    ll_event_t *e = &S->events[seq % LL_EVENTS];
    e->t_ns = ll_now_ns();
    e->level = (uint32_t)level;
    memcpy(e->text, text, sizeof(e->text));
    __atomic_store_n(&S->event_seq, seq + 1, __ATOMIC_RELEASE);

    double t = (double)(e->t_ns - S->boot_ns) / 1e9;
    printf("[%9.3f] %s%s\n", t, level == 2 ? "ALARM: " : level == 1 ? "WARN: " : "", text);
    fflush(stdout);
    if (g_slog_ok)
        slog2f(g_slog, 0, level == 2 ? SLOG2_CRITICAL : level == 1 ? SLOG2_WARNING : SLOG2_INFO,
               "%s", text);
}

static void slog_init(void)
{
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.buffer_set_name = "lifeline";
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "supervisor";
    cfg.buffer_config[0].num_pages = 4;
    slog2_buffer_t bufs[1];
    if (slog2_register(&cfg, bufs, 0) == 0) {
        g_slog = bufs[0];
        g_slog_ok = 1;
    }
}

/* ------------------------------------------------------------------------ */
static pid_t spawn_prog(const char *name, char *const extra[])
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", g_bindir, name);
    char *argv[12];
    int n = 0;
    argv[n++] = (char *)name;
    for (int i = 0; extra && extra[i] && n < 11; i++)
        argv[n++] = extra[i];
    argv[n] = NULL;

    pid_t pid;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (rc != 0) {
        ev(1, "spawn %s failed: %s", path, strerror(rc));
        return -1;
    }
    return pid;
}

static void start_comp(int c, int wait_ready)
{
    ll_comp_t *k = &S->comp[c];
    pid_t pid = spawn_prog(g_prog[c], c == LL_COMP_CONTROLD ? g_ctrl_args : NULL);
    if (pid <= 0) {
        k->state = LL_CS_RESTARTING;
        g_restart_at[c] = ll_now_ns() + 200000000ull;
        return;
    }
    if (k->state == LL_CS_RESTARTING)
        k->restarts++;
    k->pid = pid;
    k->state = LL_CS_RUNNING;
    k->started_ns = ll_now_ns();
    k->last_beat_ns = 0;               /* no heartbeat yet */
    k->mode = LL_MODE_NORMAL;
    g_restart_at[c] = 0;
    ev(0, "started %s (pid %d)", g_prog[c], pid);

    if (c == LL_COMP_SENSORD && wait_ready) {
        /* first start only: wait (bounded) until the driver registered its
         * path. Restarts never block the watchdog loop; controld simply
         * retries open() until the path is back. */
        for (int i = 0; i < 100 && access(LL_SENSOR_PATH, F_OK) != 0; i++)
            usleep(5000);
    }
}

static void enter_safe(int reason)
{
    if (!S->safe_state) {
        S->safe_reason = (uint32_t)reason;
        S->safe_since_ns = ll_now_ns();
        S->safe_state = 1;
        ev(2, "SAFE STATE: supervisor took the valve (%s); backup ventilation on",
           safe_reason_name[reason]);
    }
    if (reason == SAFE_OVERPRESSURE)
        g_trip_time = ll_now_ns();
    g_healthy_since = 0;
}

/* Minimal fixed backup ventilation: 15 bpm, valve 0.5 (~20 cmH2O) for the
 * first third of the breath, exhale port otherwise. Deliberately simple
 * enough to verify by inspection. */
static void drive_backup(uint64_t now)
{
    uint64_t tb = (now - S->safe_since_ns) % 4000000000ull;
    float v = (tb < 1333000000ull) ? 0.5f : 0.0f;
    if (S->lung_pressure > OVERPRESSURE)
        v = 0.0f;
    S->valve_cmd = v;
}

/* ------------------------------------------------------------------------ */
static void *waiter(void *arg)
{
    (void)arg;
    ll_set_prio(LL_PRIO_SUPERVISOR);
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid > 0) {
            pthread_mutex_lock(&g_exit_mtx);
            for (int i = 0; i < 32; i++)
                if (g_exits[i].pid == 0) {
                    g_exits[i].pid = pid;
                    g_exits[i].status = status;
                    break;
                }
            pthread_mutex_unlock(&g_exit_mtx);
            MsgSendPulse(g_self_coid, LL_PRIO_SUPERVISOR, LL_PULSE_CHILD_EXIT, pid);
        } else if (errno == ECHILD) {
            usleep(20000);
        }
    }
    return NULL;
}

static int take_exit_status(pid_t pid)
{
    int st = 0;
    pthread_mutex_lock(&g_exit_mtx);
    for (int i = 0; i < 32; i++)
        if (g_exits[i].pid == pid) {
            st = g_exits[i].status;
            g_exits[i].pid = 0;
            break;
        }
    pthread_mutex_unlock(&g_exit_mtx);
    return st;
}

static void on_child_exit(pid_t pid)
{
    int status = take_exit_status(pid);
    char how[48];
    if (WIFSIGNALED(status))
        snprintf(how, sizeof(how), "killed by signal %d", WTERMSIG(status));
    else
        snprintf(how, sizeof(how), "exited with status %d", WEXITSTATUS(status));

    if (pid == S->plant_pid) {
        ev(2, "lungsim (the simulated patient) %s", how);
        return;
    }
    for (int c = 0; c < LL_COMP_COUNT; c++) {
        ll_comp_t *k = &S->comp[c];
        if (k->pid != pid)
            continue;
        uint64_t now = ll_now_ns();
        k->pid = 0;
        if (c == LL_COMP_CONTROLD)
            enter_safe(SAFE_CTRL_EXIT);

        if (g_crash_window_start[c] == 0 || now - g_crash_window_start[c] > 10000000000ull) {
            g_crash_window_start[c] = now;
            g_crashes_in_window[c] = 0;
            g_backoff_ns[c] = 50000000ull;
        }
        if (++g_crashes_in_window[c] > 5) {
            k->state = LL_CS_FAILED;
            ev(2, "%s %s; 5 crashes in 10 s, giving up", g_prog[c], how);
            if (c != LL_COMP_ADVISOR)
                enter_safe(SAFE_GAVE_UP);
            return;
        }
        k->state = LL_CS_RESTARTING;
        g_restart_at[c] = now + g_backoff_ns[c];
        ev(1, "%s (pid %d) %s; restart in %llu ms", g_prog[c], pid, how,
           (unsigned long long)(g_backoff_ns[c] / 1000000ull));
        if (g_backoff_ns[c] < 1000000000ull)
            g_backoff_ns[c] *= 2;
        return;
    }
}

static void on_heartbeat(int value)
{
    int c = LL_HB_COMP(value), mode = LL_HB_MODE(value);
    if (c < 0 || c >= LL_COMP_COUNT)
        return;
    ll_comp_t *k = &S->comp[c];
    k->last_beat_ns = ll_now_ns();
    if (k->state == LL_CS_HUNG || k->state == LL_CS_STARVED) {
        if (k->state == LL_CS_STARVED)
            ev(0, "%s is running again", g_prog[c]);
        k->state = LL_CS_RUNNING;
    }
    if (c == LL_COMP_CONTROLD && (uint32_t)mode != k->mode) {
        k->mode = (uint32_t)mode;
        ev(mode == LL_MODE_NORMAL ? 0 : 1, "controller mode -> %s", ll_mode_name(mode));
        if (mode == LL_MODE_SAFE_REQUEST)
            enter_safe(SAFE_CTRL_REQUEST);
    }
}

static void on_check(void)
{
    uint64_t now = ll_now_ns();
    ll_comp_t *ctl = &S->comp[LL_COMP_CONTROLD];

    /* 1. controller liveness: the one that matters most */
    /* before the first heartbeat a process gets 2 s to start up */
    uint64_t ctl_deadline = ctl->last_beat_ns ? ctl->last_beat_ns + CTRL_HB_TIMEOUT_NS
                                              : ctl->started_ns + 2000000000ull;
    if (ctl->state == LL_CS_RUNNING && ctl->pid > 0 && now > ctl_deadline) {
        ctl->state = LL_CS_HUNG;
        enter_safe(SAFE_CTRL_HANG);
        ev(2, "controld (pid %d) missed heartbeats for %llu ms: killing it",
           ctl->pid, (unsigned long long)((now - (ctl->last_beat_ns ? ctl->last_beat_ns
                                                                  : ctl->started_ns)) / 1000000ull));
        kill(ctl->pid, SIGCONT);       /* in case it was stopped */
        kill(ctl->pid, SIGKILL);
        g_hang_reported = 1;
    }

    /* 2. independent pressure limit */
    if (S->lung_pressure > OVERPRESSURE) {
        if (!S->safe_state || S->safe_reason != SAFE_OVERPRESSURE) {
            S->safe_state = 0;          /* re-enter with the new reason */
            enter_safe(SAFE_OVERPRESSURE);
        }
        g_trip_time = now;
    }

    /* 3. advisor starvation is expected under load and harmless */
    ll_comp_t *adv = &S->comp[LL_COMP_ADVISOR];
    uint64_t adv_ref = adv->last_beat_ns ? adv->last_beat_ns : adv->started_ns;
    if (adv->state == LL_CS_RUNNING && now - adv_ref > ADV_HB_TIMEOUT_NS) {
        adv->state = LL_CS_STARVED;
        ev(1, "advisor starved by higher-priority load (by design: control unaffected)");
    }

    /* 4. pending restarts */
    for (int c = 0; c < LL_COMP_COUNT; c++)
        if (S->comp[c].state == LL_CS_RESTARTING && g_restart_at[c] && now >= g_restart_at[c])
            start_comp(c, 0);

    /* 5. safe state: drive backup, and leave it only when healthy for a while */
    if (S->safe_state) {
        drive_backup(now);
        int healthy = ctl->state == LL_CS_RUNNING && ctl->pid > 0 &&
                      ctl->last_beat_ns && now - ctl->last_beat_ns < CTRL_HB_TIMEOUT_NS &&
                      ctl->mode == LL_MODE_NORMAL &&
                      S->comp[LL_COMP_SENSORD].state == LL_CS_RUNNING &&
                      S->lung_pressure < OVERPRESSURE &&
                      S->safe_reason != SAFE_GAVE_UP &&
                      (S->safe_reason != SAFE_OVERPRESSURE || now - g_trip_time > TRIP_LATCH_NS);
        if (!healthy) {
            g_healthy_since = 0;
        } else if (!g_healthy_since) {
            g_healthy_since = now;
        } else if (now - g_healthy_since > HEALTHY_TO_EXIT_NS) {
            uint64_t ms = (now - S->safe_since_ns) / 1000000ull;
            S->safe_state = 0;
            S->safe_reason = SAFE_NONE;
            g_healthy_since = 0;
            ev(0, "system healthy again: control loop has the valve (safe state lasted %llu ms)",
               (unsigned long long)ms);
        }
    }
}

static void on_message(int rcvid, const void *buf, size_t len)
{
    const uint16_t *type = buf;
    if (len >= sizeof(ll_advisory_msg_t) && *type == LL_MSG_ADVISORY) {
        const ll_advisory_msg_t *m = buf;
        char text[sizeof(m->text) + 1];
        memcpy(text, m->text, sizeof(m->text));
        text[sizeof(m->text)] = 0;
        int level = (m->kind == LL_AN_NORMAL || m->kind == LL_AN_LEARNING) ? 0 : 2;
        ev(level, "advisor: %s (score %.2f) %s", ll_anomaly_name(m->kind), m->score, text);
        S->comp[LL_COMP_ADVISOR].last_beat_ns = ll_now_ns();
        MsgReply(rcvid, EOK, NULL, 0);
        return;
    }
    MsgError(rcvid, ENOSYS);
}

/* ------------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    int nc = 0;
    for (int i = 1; i < argc && nc < 7; i++)    /* pass options to controld */
        g_ctrl_args[nc++] = argv[i];
    g_ctrl_args[nc] = NULL;

    char self[PATH_MAX];
    snprintf(self, sizeof(self), "%s", argv[0]);
    if (strchr(self, '/'))
        snprintf(g_bindir, sizeof(g_bindir), "%s", dirname(self));
    else
        snprintf(g_bindir, sizeof(g_bindir), ".");

    ll_set_prio(LL_PRIO_SUPERVISOR);
    mlockall(MCL_CURRENT | MCL_FUTURE);
    slog_init();

    /* Slow emulators (QEMU without KVM) may need a looser heartbeat limit. */
    const char *hb = getenv("LIFELINE_HB_MS");
    if (hb && atoi(hb) > 0)
        g_ctrl_hb_timeout_ns = (uint64_t)atoi(hb) * 1000000ull;

    /* Never let a slow terminal block the safety loop: if stdout is a tty,
     * make it non-blocking (lines may be dropped, the supervisor is not).
     * The demo script redirects our output to a log file anyway. */
    if (isatty(STDOUT_FILENO))
        fcntl(STDOUT_FILENO, F_SETFL, fcntl(STDOUT_FILENO, F_GETFL) | O_NONBLOCK);

    S = ll_shm_create();
    if (!S)
        return 1;

    g_chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY);
    if (g_chid == -1) {
        perror("supervisor: ChannelCreate");
        return 1;
    }
    g_self_coid = ConnectAttach(0, 0, g_chid, _NTO_SIDE_CHANNEL, 0);
    S->sup_pid = getpid();
    S->sup_chid = g_chid;
    ev(0, "Lifeline supervisor up (pid %d, prio %d, channel %d, heartbeat limit %llu ms)",
       getpid(), LL_PRIO_SUPERVISOR, g_chid,
       (unsigned long long)(g_ctrl_hb_timeout_ns / 1000000ull));

    /* Boot into safe state: the supervisor ventilates until the control
     * loop has proven itself healthy for HEALTHY_TO_EXIT_NS. */
    enter_safe(SAFE_STARTUP);

    S->plant_pid = spawn_prog("lungsim", NULL);
    usleep(50000);
    for (int c = 0; c < LL_COMP_COUNT; c++)
        start_comp(c, 1);

    pthread_attr_t ta;
    pthread_attr_init(&ta);
    pthread_attr_setdetachstate(&ta, PTHREAD_CREATE_DETACHED);
    pthread_t wt;
    pthread_create(&wt, &ta, waiter, NULL);

    struct sigevent sev;
    SIGEV_PULSE_INIT(&sev, g_self_coid, LL_PRIO_SUPERVISOR, LL_PULSE_CHECK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &sev, &tid);
    struct itimerspec its;
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = ll_round_to_tick((int)CHECK_NS);
    its.it_interval = its.it_value;
    timer_settime(tid, 0, &its, NULL);

    union {
        struct _pulse pulse;
        uint16_t type;
        ll_advisory_msg_t adv;
        char raw[256];
    } msg;

    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(g_chid, &msg, sizeof(msg), &info);
        if (rcvid == -1)
            continue;
        if (rcvid == 0) {
            switch (msg.pulse.code) {
            case LL_PULSE_CHECK:      on_check(); break;
            case LL_PULSE_HEARTBEAT:  on_heartbeat(msg.pulse.value.sival_int); break;
            case LL_PULSE_CHILD_EXIT: on_child_exit((pid_t)msg.pulse.value.sival_int); break;
            default: break;
            }
            continue;
        }
        on_message(rcvid, &msg, (size_t)info.msglen);
    }
}
