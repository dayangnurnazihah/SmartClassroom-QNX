#ifndef SENSOR_NODE_H
#define SENSOR_NODE_H

#include <pthread.h>
#include <time.h>
#include <sys/neutrino.h>

/* Shared contract: Member 2 includes this header; agree on these values together. */
#define SENSOR_BUFFER_SIZE 8
#define SENSOR_PERIOD_MS 100
#define SENSOR_DEADLINE_MS 100
#define SENSOR_BUDGET_MS 10
#define SENSOR_PRIORITY 20
#define SENSOR_PULSE_PRIORITY 25
#define SENSOR_PULSE_ANOMALY (_PULSE_CODE_MINAVAIL + 0)
#define SENSOR_PULSE_INVALID (_PULSE_CODE_MINAVAIL + 1)

typedef struct {
    int id;
    int temperature;       /* Filtered degrees Celsius */
    int co2;               /* Filtered ppm */
    int occupancy;
    int raw_temperature;
    int raw_co2;
    int anomaly;           /* 1 = abnormal but valid reading */
    struct timespec timestamp; /* Actual sampling start, CLOCK_MONOTONIC */
} SensorData;

typedef struct {
    unsigned releases, generated, skipped, rejected, published, dropped;
    unsigned discarded_on_stop;
    unsigned anomaly_pulses, invalid_pulses, pulse_errors;
    unsigned deadline_misses, budget_overruns;
    double max_work_ms, max_response_ms, max_release_lateness_ms;
} SensorStats;

typedef struct {
    /* Module internals: Member 2 should use the public functions below. */
    SensorData buffer[SENSOR_BUFFER_SIZE];
    unsigned head, tail, count;
    pthread_mutex_t mutex;
    pthread_cond_t available;
    struct timespec heartbeat;
    int finished, failed, stop_requested;
    int anomaly_coid;      /* Borrowed connection; caller owns it. */
    int inject_faults;
    unsigned total_releases;
    SensorStats stats;     /* Only read after producer has been joined. */
} SensorNode;

/* Return 0 on success or a POSIX error number on failure. */
int sensor_init(SensorNode *node, int anomaly_coid,
                unsigned total_releases, int inject_faults);
/* Returns after total_releases events, a stop request, or a runtime failure. */
void *sensor_thread(void *arg);
/* Blocking consumer API: 1 = reading, 0 = finished/stopped, -1 = failed. */
int sensor_pop(SensorNode *node, SensorData *out);
/* Watchdog API: returns milliseconds since the last generated raw sample. */
double sensor_heartbeat_age_ms(SensorNode *node);
/* Cooperative stop: wake consumers immediately; producer checks every period.
 * Discard queued readings so the actuator cannot apply stale commands. */
void sensor_request_stop(SensorNode *node);
/* Thread-safe snapshot: nonzero once finished, failed, or stopped. */
int sensor_is_done(SensorNode *node);
/* Read stats and destroy only AFTER all users of node have been joined. */
void sensor_print_summary(const SensorNode *node);
void sensor_destroy(SensorNode *node);
#endif
