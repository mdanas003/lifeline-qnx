/*
 * Lifeline - a mixed-criticality ventilator safety supervisor for QNX 8.0
 *
 * Shared definitions: shared-memory layout, pulse codes, message formats,
 * devctl commands and priorities.
 *
 * NOT A MEDICAL DEVICE. Research / demonstration software only.
 */
#ifndef LIFELINE_H
#define LIFELINE_H

#include <stdint.h>
#include <sys/types.h>
#include <devctl.h>

/* ---- Names ------------------------------------------------------------ */
#define LL_SHM_NAME        "/lifeline"
#define LL_SENSOR_PATH     "/dev/lifeline/pressure"
#define LL_MAGIC           0x4C49464Eu   /* 'LIFN' */
#define LL_VERSION         1u

/* ---- Priorities (SCHED_FIFO) ------------------------------------------
 * Higher number = more important. The whole point of the design is that the
 * safety-relevant parts sit above everything else, and the "smart" part
 * (the advisor) sits at the bottom where it can be starved without harm.  */
#define LL_PRIO_SUPERVISOR 62   /* safety supervisor: must never be starved   */
#define LL_PRIO_PLANT      61   /* simulated patient lung ("the physics")      */
#define LL_PRIO_CONTROL    60   /* hard real-time control loop                 */
#define LL_PRIO_SENSOR     10   /* sensor driver: runs at its CLIENT's priority
                                   thanks to QNX priority inheritance          */
#define LL_PRIO_DASHBOARD  12   /* display only                                */
#define LL_PRIO_HOG         9   /* default background load (above the advisor) */
#define LL_PRIO_ADVISOR     8   /* anomaly-detection advisor (best effort)     */

/* ---- Supervised components -------------------------------------------- */
enum ll_comp {
    LL_COMP_SENSORD = 0,
    LL_COMP_CONTROLD,
    LL_COMP_ADVISOR,
    LL_COMP_COUNT
};

enum ll_comp_state {
    LL_CS_STOPPED = 0,
    LL_CS_RUNNING,
    LL_CS_RESTARTING,
    LL_CS_HUNG,
    LL_CS_STARVED,
    LL_CS_FAILED,
};

/* ---- Controller modes (reported in heartbeats) ------------------------ */
enum ll_ctrl_mode {
    LL_MODE_NORMAL = 0,      /* closed loop on live sensor                    */
    LL_MODE_SENSOR_LOST,     /* open-loop replay of the last good breath      */
    LL_MODE_SAFE_REQUEST,    /* controller asks supervisor for safe state     */
};

/* ---- Advisor verdicts --------------------------------------------------- */
enum ll_anomaly {
    LL_AN_LEARNING = 0,
    LL_AN_NORMAL,
    LL_AN_SPIKES,
    LL_AN_STUCK,
    LL_AN_DRIFT,
    LL_AN_LEAK,
};

/* ---- Sensor fault injection -------------------------------------------- */
enum ll_fault {
    LL_FAULT_NONE = 0,
    LL_FAULT_STUCK,          /* sensor freezes at its last value              */
    LL_FAULT_SPIKES,         /* random large spikes (EMI, loose connector)    */
    LL_FAULT_DRIFT,          /* offset grows by param cmH2O per second        */
    LL_FAULT_SLOW,           /* driver delays every reply by param us         */
};

/* ---- Pulse codes (0.._PULSE_CODE_MAXAVAIL) ----------------------------- */
#define LL_PULSE_TICK        1   /* periodic timer -> control loop            */
#define LL_PULSE_HEARTBEAT   2   /* value = comp | (mode << 8)                */
#define LL_PULSE_CHILD_EXIT  3   /* value = pid                               */
#define LL_PULSE_CHECK       4   /* supervisor watchdog timer                 */

#define LL_HB_VALUE(comp, mode)  ((int)(((mode) & 0xff) << 8 | ((comp) & 0xff)))
#define LL_HB_COMP(v)            ((v) & 0xff)
#define LL_HB_MODE(v)            (((v) >> 8) & 0xff)

/* ---- Messages to the supervisor (type above the _IO_* range) ----------- */
#define LL_MSG_ADVISORY      0x4C01

typedef struct {
    uint16_t type;           /* LL_MSG_ADVISORY                              */
    uint16_t kind;           /* enum ll_anomaly                              */
    float    score;          /* 0 = nothing unusual, >=1 = anomaly           */
    char     text[96];
} ll_advisory_msg_t;

/* ---- devctl() interface of the sensor resource manager ----------------- */
typedef struct {
    uint64_t t_ns;           /* CLOCK_MONOTONIC time of the sample           */
    float    pressure;       /* cmH2O                                        */
    uint32_t seq;            /* sample counter                               */
    uint32_t fault;          /* currently injected fault (for display)       */
    uint32_t reserved;
} ll_reading_t;

typedef struct {
    uint32_t mode;           /* enum ll_fault                                */
    float    param;          /* meaning depends on mode                      */
} ll_fault_t;

#define DCMD_LL_READ   __DIOF(_DCMD_MISC, 0x31, ll_reading_t)
#define DCMD_LL_FAULT  __DIOT(_DCMD_MISC, 0x32, ll_fault_t)

/* ---- Shared memory ----------------------------------------------------- */
#define LL_RING       8192     /* telemetry samples, power of two (8 s @1kHz) */
#define LL_HIST_BINS  512      /* |jitter| histogram, 1 us bins, last = overflow */
#define LL_EVENTS     64
#define LL_EVENT_LEN  112

/* sample flags */
#define LL_SF_SENSOR_OK    0x1u
#define LL_SF_TIMEOUT      0x2u
#define LL_SF_SAFE         0x4u
#define LL_SF_OPEN_LOOP    0x8u

typedef struct {
    uint64_t t_ns;
    float    p_meas;         /* what the sensor said                         */
    float    p_true;         /* what the (simulated) lung really had          */
    float    setpoint;
    float    valve;
    float    phase;          /* 0..1 position within the breath              */
    int32_t  jitter_ns;      /* wake-up interval minus period                */
    uint32_t exec_ns;        /* compute time of this cycle                   */
    uint32_t flags;
} ll_sample_t;

typedef struct {
    volatile pid_t    pid;
    volatile uint32_t state;        /* enum ll_comp_state                    */
    volatile uint32_t restarts;
    volatile uint32_t mode;         /* last reported mode                    */
    volatile uint64_t last_beat_ns;
    volatile uint64_t started_ns;
} ll_comp_t;

typedef struct {
    uint64_t t_ns;
    uint32_t level;                 /* 0 info, 1 warning, 2 alarm            */
    char     text[LL_EVENT_LEN];
} ll_event_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint64_t boot_ns;

    /* ----- supervisor identity: clients ConnectAttach() to this --------- */
    volatile pid_t    sup_pid;
    volatile int32_t  sup_chid;
    volatile pid_t    plant_pid;

    /* ----- "physical world" ---------------------------------------------- */
    volatile float    valve_cmd;     /* actuator: 0 = exhale port, 1 = supply */
    volatile float    lung_pressure; /* true airway pressure, cmH2O          */
    volatile float    lung_volume_ml;
    volatile float    leak_ml_s;     /* injectable circuit leak             */

    /* ----- safety state (written by supervisor only) --------------------- */
    volatile uint32_t safe_state;    /* 1 = supervisor owns the actuator     */
    volatile uint32_t safe_reason;
    volatile uint64_t safe_since_ns;

    /* ----- control loop telemetry (written by controld only) ------------- */
    volatile uint32_t period_ns;
    volatile uint32_t ctrl_mode;
    volatile uint64_t cycles;
    volatile uint64_t deadline_misses;
    volatile uint64_t sensor_timeouts;
    volatile uint64_t sensor_errors;
    volatile int64_t  jitter_min_ns;
    volatile int64_t  jitter_max_ns;
    volatile uint64_t jitter_abs_sum_ns;
    volatile uint64_t jitter_count;
    volatile uint32_t exec_max_ns;
    volatile uint32_t stats_reset;   /* set to 1 to ask controld to reset    */
    volatile uint64_t hist[LL_HIST_BINS];
    volatile uint64_t sample_seq;
    ll_sample_t       ring[LL_RING];

    /* ----- advisor (written by advisor only) ----------------------------- */
    volatile uint32_t an_kind;
    volatile float    an_score;
    volatile float    an_confidence;
    volatile uint64_t an_samples;
    volatile uint64_t an_last_ns;

    /* ----- supervisor bookkeeping ---------------------------------------- */
    ll_comp_t         comp[LL_COMP_COUNT];
    volatile uint64_t event_seq;
    ll_event_t        events[LL_EVENTS];
} ll_shm_t;

/* ---- Helpers (src/common.c) -------------------------------------------- */
ll_shm_t   *ll_shm_create(void);              /* supervisor only            */
ll_shm_t   *ll_shm_attach(void);              /* everyone else              */
uint64_t    ll_now_ns(void);
int         ll_set_prio(int prio);            /* SCHED_FIFO, calling thread */
int         ll_supervisor_connect(const ll_shm_t *s);
int         ll_round_to_tick(int period_ns);  /* nearest multiple of tick   */
const char *ll_comp_name(int comp);
const char *ll_mode_name(int mode);
const char *ll_anomaly_name(int kind);
const char *ll_fault_name(int fault);
const char *ll_state_name(int st);

#endif /* LIFELINE_H */
