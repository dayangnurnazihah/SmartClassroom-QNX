/* MEMBER 1 PRODUCTION MODULE -- KEEP THIS FILE WHEN INTEGRATING MEMBER 2.
 * No main(), actuator decisions, watchdog implementation or test receivers here.
 * QNX Neutrino SDP 8.0, C/POSIX threads and QNX native pulses.
 */
#include "sensor_node.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <signal.h>
#include <sched.h>
#include <stdint.h>
#include <sys/netmgr.h>

/* Private timer pulse; received on a separate internal channel, not Member 2's. */
#define TIMER_PULSE (_PULSE_CODE_MINAVAIL + 10)

static int monotonic_now(struct timespec *t) {
    return clock_gettime(CLOCK_MONOTONIC, t);
}
static double elapsed_ms(struct timespec a, struct timespec b) {
    return (b.tv_sec - a.tv_sec) * 1000.0 +
           (b.tv_nsec - a.tv_nsec) / 1000000.0;
}
static void add_period(struct timespec *t) {
    t->tv_nsec += SENSOR_PERIOD_MS * 1000000L;
    if (t->tv_nsec >= 1000000000L) {
        t->tv_sec++;
        t->tv_nsec -= 1000000000L;
    }
}
static void update_max(double *max, double value) {
    if (value > *max) *max = value;
}

int sensor_init(SensorNode *node, int anomaly_coid,
                unsigned total_releases, int inject_faults) {
    if (!node || anomaly_coid < 0 || total_releases == 0) return EINVAL;
    memset(node, 0, sizeof(*node));
    node->anomaly_coid = anomaly_coid;
    node->total_releases = total_releases;
    node->inject_faults = inject_faults;
    if (monotonic_now(&node->heartbeat) == -1) return errno;

    /* Member 2 shares this mutex indirectly via sensor_pop(). Priority
     * inheritance reduces inversion when the higher-priority consumer waits. */
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc) return rc;
    rc = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
    if (!rc) rc = pthread_mutex_init(&node->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    if (rc) return rc;
    rc = pthread_cond_init(&node->available, NULL);
    if (rc) pthread_mutex_destroy(&node->mutex);
    return rc;
}

/* Small deterministic noise generator. No process-global rand() state.
 * Fixed seed and deterministic fault IDs make tests reproducible. */
static int noise(uint32_t *state, int amplitude) {
    *state = *state * UINT32_C(1664525) + UINT32_C(1013904223);
    return (int)((*state >> 8) % (unsigned)(2 * amplitude + 1)) - amplitude;
}
static SensorData simulate(unsigned id, uint32_t *state, int faults) {
    SensorData d = {0};
    d.id = (int)id;
    /* Simulate empty, then occupied, then empty classroom contexts. */
    unsigned phase = (id - 1) % 25;
    d.occupancy = phase < 2 || phase >= 20 ? 0 : 25;
    int base_temp = d.occupancy ? 29 : 24;
    int base_co2 = d.occupancy ? 1050 : 500;
    d.raw_temperature = base_temp + noise(state, 2);
    d.raw_co2 = base_co2 + noise(state, 40);
    if (faults && id == 3) d.raw_co2 = 1550; /* Valid but abnormal. */
    if (faults && id == 5) d.raw_co2 = -100; /* Impossible sample. */
    d.temperature = d.raw_temperature;
    d.co2 = d.raw_co2;
    return d;
}

/* Reject implausible readings; use previous accepted value to suppress
 * small fluctuations only while occupancy context remains unchanged.
 * Large changes pass through, so an anomaly is not averaged away. */
static int filter(SensorData *d, const SensorData *previous, int have_previous) {
    if (d->raw_temperature < 0 || d->raw_temperature > 60 ||
        d->raw_co2 < 250 || d->raw_co2 > 5000 ||
        d->occupancy < 0 || d->occupancy > 40) return 0;
    d->anomaly = (d->occupancy > 0 && d->raw_co2 > 1400) ||
                 d->raw_co2 > 1800;
    /* Do not smooth across occupancy changes or an abnormal sample. */
    if (have_previous && d->occupancy == previous->occupancy &&
        !d->anomaly && !previous->anomaly) {
        if (abs(d->raw_temperature - previous->temperature) <= 1)
            d->temperature = previous->temperature;
        if (abs(d->raw_co2 - previous->co2) <= 30)
