#ifndef ACTUATOR_CTRL_H
#define ACTUATOR_CTRL_H

#include "sensor_node.h"
#include "ipc_protocol.h"
#include <pthread.h>
#include <time.h>
#include <sys/neutrino.h>
#include <stdatomic.h>

/* ---- Shared real-time task parameters ---- */
#define ACTUATOR_PRIORITY       30          /* Highest SCHED_FIFO priority */
#define ACTUATOR_DEADLINE_MS    SENSOR_DEADLINE_MS   /* 100 ms relative D_i */
#define ACTUATOR_BUDGET_MS      5           /* Proposed CPU budget, not proven WCET */
#define WATCHDOG_PRIORITY       15          /* Below sensor; must not starve */
#define WATCHDOG_PERIOD_MS      200         /* liveness check period (T_i) */
#define WATCHDOG_BUDGET_MS      5           /* watchdog CPU execution budget (C_i) */
#define WATCHDOG_DEADLINE_MS    WATCHDOG_PERIOD_MS /* check completion deadline (D_i) */
#define WATCHDOG_TIMEOUT_MS     450         /* > 4 sensor periods; catches six missed samples */

/* Control thresholds (aligned with sensor anomaly classification) */
#define CO2_VENTILATE_PPM       1000
#define CO2_WARNING_PPM         1400
#define TEMP_VENTILATE_C        30
#define WD_PULSE_LIVENESS  (_PULSE_CODE_MINAVAIL + 40)
#define WD_PULSE_TIMEOUT   (_PULSE_CODE_MINAVAIL + 41)

/* Fault-injection / baseline switches (set at runtime via argv) */
typedef enum {
    MODE_RESOLVED = 0,   /* PI mutex, bounded sections */
    MODE_BASELINE = 1    /* No PI; controlled contention is in concurrency_demo */
} RunMode;

typedef struct {
    unsigned processed;
    unsigned deadline_misses;
    unsigned budget_overruns;
    unsigned ventilation_on;
    unsigned warnings;
    double   max_exec_ms;      /* Observed thread CPU time, not a WCET proof */
    double   max_wall_ms;      /* Control entry -> applied simulated output */
    double   max_response_ms;  /* Actual sampling start -> applied output */
    double   max_block_ms;     /* Whole sensor_pop call, including idle wait */
    unsigned timeouts, pulse_errors, discarded_after_pop;
    unsigned ipc_errors, ipc_rejections;
    double watchdog_max_exec_ms, watchdog_max_wall_ms, watchdog_max_response_ms;
    unsigned watchdog_budget_overruns, watchdog_deadline_misses;
} ActuatorStats;

typedef struct {
    SensorNode       *sensor;      /* Borrowed; producer owns lifetime */
    pthread_mutex_t   stats_mutex; /* Guards stats and simulated output state */
    ActuatorStats     stats;
    atomic_int        stop;
    atomic_int        failed;
    int               ventilation, warning;
    RunMode           mode;
    int               watchdog_chid;   /* Channel for watchdog pulses   */
    int               watchdog_coid;   /* Self connection               */
    int               ipc_coid;        /* Broker connection; -1 if disabled */
    uint32_t          ipc_sequence;
} ActuatorCtrl;

/* Initialise the actuator + stats mutex (PI protocol). Returns 0 or errno. */
int actuator_init(ActuatorCtrl *act, SensorNode *sensor,
                  RunMode mode, int watchdog_chid, int watchdog_coid);

/* pthread entry: SCHED_FIFO at ACTUATOR_PRIORITY. Consumes via sensor_pop(). */
void *actuator_thread(void *arg);

/* pthread entry: watchdog. Sends pulses to watchdog_coid if heartbeat stale. */
void *watchdog_thread(void *arg);
/* Failure path: latch fail-safe outputs, wake consumer and stop producer. */
void actuator_request_stop(ActuatorCtrl *act);

/* Print the WCET/timing report. Call AFTER actuator + watchdog joined. */
void actuator_print_summary(const ActuatorCtrl *act);

/* Destroy resources (stats mutex). Do NOT touch SensorNode here. */
void actuator_destroy(ActuatorCtrl *act);
/* Attach the connected IPC broker after it has registered its QNX name. */
void actuator_set_ipc_connection(ActuatorCtrl *act, int coid);

#endif
