#ifndef ACTUATOR_CTRL_H
#define ACTUATOR_CTRL_H

#include "sensor_node.h"
#include <pthread.h>
#include <time.h>
#include <sys/neutrino.h>

/* ---- Shared timing parameters (align with Member 1's header) ---- */
#define ACTUATOR_PRIORITY       30          /* Highest SCHED_FIFO priority */
#define ACTUATOR_DEADLINE_MS    SENSOR_DEADLINE_MS   /* 100 ms relative D_i */
#define ACTUATOR_BUDGET_MS      5           /* C_i: worst-case control work */
#define WATCHDOG_PRIORITY       15          /* Below sensor; must not starve */
#define WATCHDOG_PERIOD_MS      200         /* liveness check period */
#define WATCHDOG_TIMEOUT_MS     500         /* > 2.5 periods since heartbeat */

/* Control thresholds (match Member 1's anomaly definition) */
#define CO2_VENTILATE_PPM       1000
#define CO2_WARNING_PPM         1400
#define TEMP_VENTILATE_C        30

/* Fault-injection / baseline switches (set at runtime via argv) */
typedef enum {
    MODE_RESOLVED = 0,   /* QNX-correct: PI mutex, bounded sections */
    MODE_BASELINE = 1    /* Deliberately broken: plain mutex + long CS */
} RunMode;

typedef struct {
    unsigned processed;
    unsigned deadline_misses;
    unsigned budget_overruns;
    unsigned ventilation_on;
    unsigned warnings;
    double   max_exec_ms;      /* WCET observed (C_i)          */
    double   max_response_ms;  /* Release -> completion (D_i)  */
    double   max_block_ms;     /* Time blocked on sensor_pop() */
} ActuatorStats;

typedef struct {
    SensorNode       *sensor;      /* Borrowed; producer owns lifetime */
    pthread_mutex_t   stats_mutex; /* Guards stats; also the PI demo    */
    ActuatorStats     stats;
    volatile int      stop;        /* Set by watchdog or main on timeout */
    RunMode           mode;
    int               watchdog_chid;   /* Channel for watchdog pulses   */
    int               watchdog_coid;   /* Self connection               */
} ActuatorCtrl;

/* Initialise the actuator + stats mutex (PI protocol). Returns 0 or errno. */
int actuator_init(ActuatorCtrl *act, SensorNode *sensor,
                  RunMode mode, int watchdog_chid, int watchdog_coid);

/* pthread entry: SCHED_FIFO at ACTUATOR_PRIORITY. Consumes via sensor_pop(). */
void *actuator_thread(void *arg);

/* pthread entry: watchdog. Sends pulses to watchdog_coid if heartbeat stale. */
void *watchdog_thread(void *arg);

/* Print the WCET/timing report. Call AFTER actuator + watchdog joined. */
void actuator_print_summary(const ActuatorCtrl *act);

/* Destroy resources (stats mutex). Do NOT touch SensorNode here. */
void actuator_destroy(ActuatorCtrl *act);

#endif
