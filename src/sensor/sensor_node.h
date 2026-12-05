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
    int finished, failed;
    int anomaly_coid;      /* Borrowed connection; caller owns it. */
    int inject_faults;
    unsigned total_releases;
    SensorStats stats;     /* Only read after producer has been joined. */
} SensorNode;

/* Return 0 on success or a POSIX error number on failure. */
int sensor_init(SensorNode *node, int anomaly_coid,
                unsigned total_releases, int inject_faults);
/* Pass &node to pthread_create; returns after total_releases timer events. */
void *sensor_thread(void *arg);
/* Blocking consumer API: 1 = reading, 0 = finished, -1 = producer failed. */
int sensor_pop(SensorNode *node, SensorData *out);
/* Watchdog API: returns milliseconds since the last generated raw sample. */
double sensor_heartbeat_age_ms(SensorNode *node);
/* Read stats and destroy only AFTER all users of node have been joined. */
void sensor_print_summary(const SensorNode *node);
void sensor_destroy(SensorNode *node);
#endif
