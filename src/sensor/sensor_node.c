/* Sensor subsystem: periodic sampling, context-aware filtering, bounded
 * ring-buffer publication and QNX pulse notifications. QNX Neutrino SDP 8.0.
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

/* Private timer pulse received on the sensor thread's channel. */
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

    /* The consumer waits through sensor_pop(); priority inheritance limits
     * inversion while the higher-priority actuator waits for this mutex. */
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
            d->co2 = previous->co2;
    }
    return 1;
}

/* Only the producer writes statistics; readers wait until it is joined. */
static void notify(SensorNode *node, int code, int value, unsigned *sent) {
    if (MsgSendPulse(node->anomaly_coid, SENSOR_PULSE_PRIORITY,
                     code, value) == -1) {
        node->stats.pulse_errors++;
        perror("sensor MsgSendPulse");
    } else {
        (*sent)++;
    }
}

static void publish(SensorNode *node, const SensorData *d) {
    pthread_mutex_lock(&node->mutex);
    if (node->stop_requested) {
        pthread_mutex_unlock(&node->mutex);
        return;
    }
    /* Keep the freshest data if the consumer falls behind. */
    if (node->count == SENSOR_BUFFER_SIZE) {
        node->tail = (node->tail + 1) % SENSOR_BUFFER_SIZE;
        node->count--;
        node->stats.dropped++;
    }
    node->buffer[node->head] = *d;
    node->head = (node->head + 1) % SENSOR_BUFFER_SIZE;
    node->count++;
    node->stats.published++;
    pthread_cond_signal(&node->available);
    pthread_mutex_unlock(&node->mutex);
}

void *sensor_thread(void *arg) {
    SensorNode *node = arg;
    int chid = -1, coid = -1, timer_created = 0, error = 0;
    timer_t timer;
    struct sigevent event;
    struct itimerspec spec = {0};
    struct timespec release;
    SensorData previous = {0};
    int have_previous = 0;
    uint32_t state = UINT32_C(1);
    struct sched_param param = { .sched_priority = SENSOR_PRIORITY };

    if (!node) return NULL;
    if (sensor_is_done(node)) goto done;
    error = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (error) goto done;

    chid = ChannelCreate(0);
    if (chid == -1) { error = errno; goto done; }
    coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) { error = errno; goto done; }
    SIGEV_PULSE_INIT(&event, coid, SENSOR_PRIORITY, TIMER_PULSE, 0);
    if (timer_create(CLOCK_MONOTONIC, &event, &timer) == -1) {
        error = errno; goto done;
    }
    timer_created = 1;
    if (monotonic_now(&release) == -1) { error = errno; goto done; }
    add_period(&release);
    spec.it_value = release;
    spec.it_interval.tv_sec = SENSOR_PERIOD_MS / 1000;
    spec.it_interval.tv_nsec = (SENSOR_PERIOD_MS % 1000) * 1000000L;
    if (timer_settime(timer, TIMER_ABSTIME, &spec, NULL) == -1) {
        error = errno; goto done;
    }

    for (unsigned i = 0; i < node->total_releases; ) {
        struct _pulse pulse;
        struct timespec start, end;
        if (sensor_is_done(node)) break;
        /* Bound the wait even if the timer fails to deliver a pulse. */
        uint64_t timeout = UINT64_C(2) * SENSOR_PERIOD_MS * UINT64_C(1000000);
        if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE,
                         NULL, &timeout, NULL) == -1) {
            error = errno; break;
        }
        if (MsgReceivePulse(chid, &pulse, sizeof(pulse), NULL) == -1) {
            if (errno == EINTR) continue;
            if (errno == ETIMEDOUT && sensor_is_done(node)) break;
            error = errno; break;
        }
        if (sensor_is_done(node)) break;
        if (pulse.code != TIMER_PULSE) continue;
        if (monotonic_now(&start) == -1) { error = errno; break; }
        unsigned id = ++i;
        node->stats.releases++;
        printf("[KERNEL_TS] sensor_release #%u=%lld.%09ld\n",
               id, (long long)start.tv_sec, start.tv_nsec);
        update_max(&node->stats.max_release_lateness_ms,
                   elapsed_ms(release, start));

        /* Six missing samples simulate a sensor outage (>500 ms).
         * Timer releases continue, but the heartbeat must remain stale. */
        if (node->inject_faults && id >= 10 && id <= 15) {
            node->stats.skipped++;
        } else {
            SensorData d = simulate(id, &state, node->inject_faults);
            d.timestamp = start;
            node->stats.generated++;
            pthread_mutex_lock(&node->mutex);
            node->heartbeat = start;
            pthread_mutex_unlock(&node->mutex);
            if (!filter(&d, &previous, have_previous)) {
                node->stats.rejected++;
                notify(node, SENSOR_PULSE_INVALID, d.id,
                       &node->stats.invalid_pulses);
            } else {
                previous = d;
                have_previous = 1;
                publish(node, &d);
                if (d.anomaly)
                    notify(node, SENSOR_PULSE_ANOMALY, d.raw_co2,
                           &node->stats.anomaly_pulses);
            }
        }
        if (monotonic_now(&end) == -1) { error = errno; break; }
        double work = elapsed_ms(start, end);
        double response = elapsed_ms(release, end);
        update_max(&node->stats.max_work_ms, work);
        update_max(&node->stats.max_response_ms, response);
        if (work > SENSOR_BUDGET_MS) node->stats.budget_overruns++;
        if (response > SENSOR_DEADLINE_MS) node->stats.deadline_misses++;
        add_period(&release);
    }

done:
    if (timer_created && timer_delete(timer) == -1 && !error) error = errno;
    if (coid != -1) ConnectDetach(coid);
    if (chid != -1) ChannelDestroy(chid);
    if (error) fprintf(stderr, "sensor_thread: %s\n", strerror(error));
    /* Wake a consumer on both normal completion and startup/runtime failure. */
    pthread_mutex_lock(&node->mutex);
    node->failed = error != 0;
    node->finished = 1;
    pthread_cond_broadcast(&node->available);
    pthread_mutex_unlock(&node->mutex);
    return NULL;
}

int sensor_pop(SensorNode *node, SensorData *out) {
    if (!node || !out) return -1;
    int rc = pthread_mutex_lock(&node->mutex);
    if (rc) return -1;
    while (!node->count && !node->finished && !node->failed && !node->stop_requested) {
        rc = pthread_cond_wait(&node->available, &node->mutex);
        if (rc) { pthread_mutex_unlock(&node->mutex); return -1; }
    }
    int result;
    if (node->failed) result = -1;
    else if (node->stop_requested) result = 0;
    else if (!node->count) result = 0;
    else {
        *out = node->buffer[node->tail];
        node->tail = (node->tail + 1) % SENSOR_BUFFER_SIZE;
        node->count--;
        result = 1;
    }
    pthread_mutex_unlock(&node->mutex);
    return result;
}

double sensor_heartbeat_age_ms(SensorNode *node) {
    struct timespec heartbeat, now;
    if (!node || pthread_mutex_lock(&node->mutex)) return -1.0;
    heartbeat = node->heartbeat;
    pthread_mutex_unlock(&node->mutex);
    if (monotonic_now(&now) == -1) return -1.0;
    return elapsed_ms(heartbeat, now);
}

void sensor_request_stop(SensorNode *node) {
    if (!node) return;
    pthread_mutex_lock(&node->mutex);
    node->stop_requested = 1;
    node->stats.discarded_on_stop += node->count;
    node->count = 0;
    node->tail = node->head;
    pthread_cond_broadcast(&node->available);
    pthread_mutex_unlock(&node->mutex);
}

int sensor_is_done(SensorNode *node) {
    if (!node) return 1;
    pthread_mutex_lock(&node->mutex);
    int done = node->finished || node->failed || node->stop_requested;
    pthread_mutex_unlock(&node->mutex);
    return done;
}


void sensor_print_summary(const SensorNode *node)
{
    if (!node) return;

    const SensorStats *s = &node->stats;

    printf("\n");
    printf("+==============================================================+\n");
    printf("|                        SENSOR SUMMARY                        |\n");
    printf("+==============================================================+\n");

    printf("\n[ GENERATION ]\n");
    printf("  Timer events          : %u\n", s->releases);
    printf("  Generated readings    : %u\n", s->generated);
    printf("  Skipped readings      : %u\n", s->skipped);
    printf("  Rejected readings     : %u\n", s->rejected);

    printf("\n[ BUFFER STATUS ]\n");
    printf("  Published readings    : %u\n", s->published);
    printf("  Buffer drops          : %u\n", s->dropped);
    printf("  Discarded on stop     : %u\n", s->discarded_on_stop);
    printf("  Remaining in buffer   : %u\n", node->count);
    printf("  Stop requested        : %s\n",
           node->stop_requested ? "YES" : "NO");

    printf("\n[ EVENT MONITORING ]\n");
    printf("  Anomaly pulses        : %u\n", s->anomaly_pulses);
    printf("  Invalid pulses        : %u\n", s->invalid_pulses);
    printf("  Pulse errors          : %u\n", s->pulse_errors);

    printf("\n[ TIMING PERFORMANCE ]\n");
    printf("  Maximum work          : %.3f ms\n", s->max_work_ms);
    printf("  Maximum response      : %.3f ms\n", s->max_response_ms);
    printf("  Release lateness      : %.3f ms\n",
           s->max_release_lateness_ms);
    printf("  Budget overruns       : %u\n", s->budget_overruns);
    printf("  Deadline misses       : %u\n", s->deadline_misses);

    printf("\n[ FINAL STATUS ]\n");
    printf("  Producer              : %s\n",
           node->failed ? "FAILED" : "COMPLETED");
    printf("+==============================================================+\n");
}


void sensor_destroy(SensorNode *node) {
    if (!node) return;
    pthread_cond_destroy(&node->available);
    pthread_mutex_destroy(&node->mutex);
}
