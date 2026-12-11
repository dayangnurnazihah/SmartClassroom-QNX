/* Actuator and watchdog subsystem.
 * QNX Neutrino SDP 8.0, POSIX threads, SCHED_FIFO and priority-inheritance
 * mutexes. Consumes sensor readings through the sensor module API.
 * Controlled baseline/resolution contention is isolated in concurrency_demo.
 */
#include "actuator_ctrl.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sched.h>
#include <stdint.h>
#include <sys/neutrino.h>

static double elapsed_ms(struct timespec a, struct timespec b) {
    return (b.tv_sec - a.tv_sec) * 1000.0 + (b.tv_nsec - a.tv_nsec) / 1000000.0;
}
static void update_max(double *max, double value) {
    if (value > *max) *max = value;
}
static int set_fifo(int priority, const char *name) {
    struct sched_param p = { .sched_priority = priority };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &p);
    if (rc) fprintf(stderr, "[%s] SCHED_FIFO failed: %s\n", name, strerror(rc));
    else printf("[%s] SCHED_FIFO priority %d\n", name, priority);
    return rc;
}

void actuator_request_stop(ActuatorCtrl *act) {
    atomic_store(&act->failed, 1);
    atomic_store(&act->stop, 1);
    pthread_mutex_lock(&act->stats_mutex);
    /* Simulation fail-safe: ventilate and warn on sensor failure.
     * The stop latch prevents later readings from overwriting this state. */
    act->ventilation = 1;
    act->warning = 1;
    pthread_mutex_unlock(&act->stats_mutex);
    sensor_request_stop(act->sensor);
}

static void publish_telemetry(ActuatorCtrl *act, const SensorData *d,
                              int vent, int warn)
{
    if (act->ipc_coid < 0) return;

    IPCMessage m;
    IPCResponse response;
    memset(&m, 0, sizeof(m));
    memset(&response, 0, sizeof(response));
    m.message_type = IPC_MSG_TELEMETRY;
    m.version = IPC_PROTOCOL_VERSION;
    m.sequence_number = ++act->ipc_sequence;
    m.auth_token = IPC_AUTH_TOKEN;
    m.payload.telemetry.reading_id = (uint32_t)d->id;
    m.payload.telemetry.raw_temperature = d->raw_temperature;
    m.payload.telemetry.raw_co2 = d->raw_co2;
    m.payload.telemetry.temperature = d->temperature;
    m.payload.telemetry.co2 = d->co2;
    m.payload.telemetry.occupancy = d->occupancy;
    m.payload.telemetry.anomaly = (uint8_t)(d->anomaly != 0);
    m.payload.telemetry.actuator.ventilation_on = (uint8_t)(vent != 0);
    m.payload.telemetry.actuator.warning_active = (uint8_t)(warn != 0);
    m.payload.telemetry.timestamp_ns =
        (uint64_t)d->timestamp.tv_sec * UINT64_C(1000000000) +
        (uint64_t)d->timestamp.tv_nsec;
    ipc_prepare_message(&m);

    if (MsgSend(act->ipc_coid, &m, sizeof(m),
                &response, sizeof(response)) == -1) {
        int saved_errno = errno;
        pthread_mutex_lock(&act->stats_mutex);
        act->stats.ipc_errors++;
        pthread_mutex_unlock(&act->stats_mutex);
        fprintf(stderr, "[IPC CLIENT] telemetry #%d send failed: %s\n",
                d->id, strerror(saved_errno));
    } else if (response.status != IPC_STATUS_OK) {
        pthread_mutex_lock(&act->stats_mutex);
        act->stats.ipc_rejections++;
        pthread_mutex_unlock(&act->stats_mutex);
        fprintf(stderr, "[IPC CLIENT] broker rejected telemetry #%d: status=%d\n",
                d->id, response.status);
    } else {
        printf("[IPC CLIENT] telemetry #%d accepted by broker\n", d->id);
    }
}

static int process_reading(ActuatorCtrl *act, const SensorData *d, double wait_ms) {
    struct timespec start, end, cpu_start, cpu_end;
    if (clock_gettime(CLOCK_MONOTONIC, &start) == -1 ||
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_start) == -1) return errno;
    int vent = d->co2 >= CO2_VENTILATE_PPM || d->temperature >= TEMP_VENTILATE_C;
    int warn = d->co2 >= CO2_WARNING_PPM || d->anomaly;
    pthread_mutex_lock(&act->stats_mutex);
    if (atomic_load(&act->stop)) {
        act->stats.discarded_after_pop++;
        pthread_mutex_unlock(&act->stats_mutex);
        return 0;
    }
    /* Simulated device write; no fabricated busy loop or timing guarantee. */
    act->ventilation = vent;
    act->warning = warn;
    if (clock_gettime(CLOCK_MONOTONIC, &end) == -1 ||
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end) == -1) {
        int error = errno;
        pthread_mutex_unlock(&act->stats_mutex);
        return error;
    }
    double cpu = elapsed_ms(cpu_start, cpu_end);
    double wall = elapsed_ms(start, end);
    double response = elapsed_ms(d->timestamp, end);
    act->stats.processed++;
    act->stats.ventilation_on += vent;
    act->stats.warnings += warn;
    update_max(&act->stats.max_exec_ms, cpu);
    update_max(&act->stats.max_wall_ms, wall);
    update_max(&act->stats.max_response_ms, response);
    update_max(&act->stats.max_block_ms, wait_ms);
    if (cpu > ACTUATOR_BUDGET_MS) act->stats.budget_overruns++;
    if (response > ACTUATOR_DEADLINE_MS) act->stats.deadline_misses++;
    pthread_mutex_unlock(&act->stats_mutex);
    /* Console output and bookkeeping are outside the measured control path. */
    printf("[ACTUATOR] #%d T=%d C CO2=%d ppm occ=%d | vent=%s warn=%s\n",
           d->id, d->temperature, d->co2, d->occupancy,
           vent ? "ON" : "OFF", warn ? "YES" : "no");
    printf("[ACTUATOR][TIMING] cpu=%.3f ms wall=%.3f ms sample-to-output=%.3f ms %s\n",
           cpu, wall, response, response <= ACTUATOR_DEADLINE_MS ? "MET" : "MISSED");
    printf("[KERNEL_TS] sample #%d release=%lld.%09ld output=%lld.%09ld response=%.3f ms\n",
           d->id, (long long)d->timestamp.tv_sec, d->timestamp.tv_nsec,
           (long long)end.tv_sec, end.tv_nsec, response);
    /* IPC is deliberately outside the measured control path. */
    publish_telemetry(act, d, vent, warn);
    return 0;
}

int actuator_init(ActuatorCtrl *act, SensorNode *sensor,
                  RunMode mode, int watchdog_chid, int watchdog_coid) {
    if (!act || !sensor || watchdog_chid < 0 || watchdog_coid < 0) return EINVAL;
    memset(act, 0, sizeof(*act));
    atomic_init(&act->stop, 0);
    atomic_init(&act->failed, 0);
    act->sensor = sensor;
    act->mode = mode;
    act->watchdog_chid = watchdog_chid;
    act->watchdog_coid = watchdog_coid;
    act->ipc_coid = -1;
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc) return rc;
    rc = pthread_mutexattr_setprotocol(&attr, mode == MODE_BASELINE
                                      ? PTHREAD_PRIO_NONE : PTHREAD_PRIO_INHERIT);
    if (!rc) rc = pthread_mutex_init(&act->stats_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    return rc;
}

void *actuator_thread(void *arg) {
    ActuatorCtrl *act = arg;
    if (set_fifo(ACTUATOR_PRIORITY, "ACTUATOR")) {
        actuator_request_stop(act); return NULL;
    }
    while (!atomic_load(&act->stop)) {
        SensorData d;
        struct timespec before, after;
        if (clock_gettime(CLOCK_MONOTONIC, &before) == -1) {
            actuator_request_stop(act); break;
        }
        int result = sensor_pop(act->sensor, &d);
        if (result < 0) { actuator_request_stop(act); break; }
        if (!result) break;
        if (clock_gettime(CLOCK_MONOTONIC, &after) == -1 ||
            process_reading(act, &d, elapsed_ms(before, after))) {
            actuator_request_stop(act); break;
        }
    }
    /* Normal EOF also ends the watchdog, after the buffer has been drained. */
    atomic_store(&act->stop, 1);
    printf("[ACTUATOR] exiting\n");
    return NULL;
}

static int send_watchdog_pulse(ActuatorCtrl *act, int code, int age) {
    if (MsgSendPulse(act->watchdog_coid, SENSOR_PULSE_PRIORITY, code, age) != -1)
        return 0;
    perror("watchdog MsgSendPulse");
    pthread_mutex_lock(&act->stats_mutex);
    act->stats.pulse_errors++;
    pthread_mutex_unlock(&act->stats_mutex);
    actuator_request_stop(act);
    return -1;
}

void *watchdog_thread(void *arg)
{
    ActuatorCtrl *act = arg;
    if (set_fifo(WATCHDOG_PRIORITY, "WATCHDOG")) {
        actuator_request_stop(act);
        return NULL;
    }

    struct timespec next;
    if (clock_gettime(CLOCK_MONOTONIC, &next) == -1) {
        actuator_request_stop(act);
        return NULL;
    }

    while (!atomic_load(&act->stop)) {
        next.tv_nsec += WATCHDOG_PERIOD_MS * 1000000L;
        if (next.tv_nsec >= 1000000000L) {
            next.tv_sec++;
            next.tv_nsec -= 1000000000L;
        }

        int rc;
        do {
            rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        } while (rc == EINTR);
        if (rc != 0) {
            actuator_request_stop(act);
            break;
        }
        if (atomic_load(&act->stop) || sensor_is_done(act->sensor)) break;

        struct timespec wall_start, wall_end, cpu_start, cpu_end;
        if (clock_gettime(CLOCK_MONOTONIC, &wall_start) == -1 ||
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_start) == -1) {
            actuator_request_stop(act);
            break;
        }

        int should_exit = 0;
        double age = sensor_heartbeat_age_ms(act->sensor);
        if (age < 0.0) {
            actuator_request_stop(act);
            should_exit = 1;
        } else if (age > WATCHDOG_TIMEOUT_MS) {
            pthread_mutex_lock(&act->stats_mutex);
            act->stats.timeouts++;
            pthread_mutex_unlock(&act->stats_mutex);

            /* Apply the local fail-safe before attempting asynchronous event
             * delivery, so a failed pulse cannot suppress the safety action. */
            actuator_request_stop(act);
            printf("[WATCHDOG] TIMEOUT: heartbeat age %.1f ms > %d ms; FAIL-SAFE vent=ON warn=YES\n",
                   age, WATCHDOG_TIMEOUT_MS);
            (void)send_watchdog_pulse(act, WD_PULSE_TIMEOUT, (int)age);
            should_exit = 1;
        } else if (send_watchdog_pulse(act, WD_PULSE_LIVENESS, (int)age) != 0) {
            should_exit = 1;
        }

        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end) == -1 ||
            clock_gettime(CLOCK_MONOTONIC, &wall_end) == -1) {
            actuator_request_stop(act);
            break;
        }

        double cpu_ms = elapsed_ms(cpu_start, cpu_end);
        double wall_ms = elapsed_ms(wall_start, wall_end);
        double response_ms = elapsed_ms(next, wall_end);
        pthread_mutex_lock(&act->stats_mutex);
        update_max(&act->stats.watchdog_max_exec_ms, cpu_ms);
        update_max(&act->stats.watchdog_max_wall_ms, wall_ms);
        update_max(&act->stats.watchdog_max_response_ms, response_ms);
        if (cpu_ms > WATCHDOG_BUDGET_MS)
            act->stats.watchdog_budget_overruns++;
        if (response_ms > WATCHDOG_DEADLINE_MS)
            act->stats.watchdog_deadline_misses++;
        pthread_mutex_unlock(&act->stats_mutex);

        printf("[WATCHDOG][TIMING] cpu=%.3f ms wall=%.3f ms release-to-complete=%.3f ms budget=%d ms deadline=%d ms %s\n",
               cpu_ms, wall_ms, response_ms, WATCHDOG_BUDGET_MS, WATCHDOG_DEADLINE_MS,
               (cpu_ms <= WATCHDOG_BUDGET_MS && response_ms <= WATCHDOG_DEADLINE_MS) ?
                   "MET" : "MISSED");
        if (should_exit) break;
    }

    printf("[WATCHDOG] exiting\n");
    return NULL;
}

void actuator_print_summary(const ActuatorCtrl *act)
{
    if (!act) return;

    const ActuatorStats *s = &act->stats;

    printf("\n");
    printf("+==============================================================+\n");
    printf("|                      ACTUATOR / WATCHDOG                     |\n");
    printf("+==============================================================+\n");

    printf("\n[ CONTROL PERFORMANCE ]\n");
    printf("  Readings processed    : %u\n", s->processed);
    printf("  Ventilation ON        : %u\n", s->ventilation_on);
    printf("  Warnings activated    : %u\n", s->warnings);

    printf("\n[ TIMING PERFORMANCE ]\n");
    printf("  Maximum CPU time      : %.3f ms (budget: %d ms)\n",
           s->max_exec_ms, ACTUATOR_BUDGET_MS);
    printf("  Maximum wall time     : %.3f ms\n", s->max_wall_ms);
    printf("  Sample-to-output      : %.3f ms (deadline: %d ms)\n",
           s->max_response_ms, ACTUATOR_DEADLINE_MS);
    printf("  Sensor pop wait       : %.3f ms\n", s->max_block_ms);

    printf("\n[ WATCHDOG / ERROR STATUS ]\n");
    printf("  Deadline misses       : %u\n", s->deadline_misses);
    printf("  CPU budget overruns   : %u\n", s->budget_overruns);
    printf("  Watchdog timeouts     : %u\n", s->timeouts);
    printf("  Pulse errors          : %u\n", s->pulse_errors);
    printf("  Discarded after stop  : %u\n", s->discarded_after_pop);
    printf("  IPC send errors       : %u\n", s->ipc_errors);
    printf("  IPC broker rejections : %u\n", s->ipc_rejections);
    printf("  Watchdog max CPU time : %.3f ms (budget: %d ms)\n",
           s->watchdog_max_exec_ms, WATCHDOG_BUDGET_MS);
    printf("  Watchdog max wall time: %.3f ms\n", s->watchdog_max_wall_ms);
    printf("  Watchdog max response : %.3f ms (deadline: %d ms)\n",
           s->watchdog_max_response_ms, WATCHDOG_DEADLINE_MS);
    printf("  Watchdog budget misses: %u\n", s->watchdog_budget_overruns);
    printf("  Watchdog deadline miss: %u\n", s->watchdog_deadline_misses);

    printf("\n[ SIMULATED ACTUATOR OUTPUTS ]\n");
    printf("  Ventilation           : %s\n",
           act->ventilation ? "ON" : "OFF");
    printf("  Warning alarm         : %s\n",
           act->warning ? "ACTIVE" : "INACTIVE");

    printf("\n[ FINAL STATUS ]\n");

    if (atomic_load(&act->failed)) {
        printf("  Controller            : FAULT / FAIL-SAFE\n");
    } else if (s->deadline_misses || s->budget_overruns) {
        printf("  Controller            : TIMING TARGET MISSED\n");
    } else {
        printf("  Controller            : CONTROL TIMING TARGETS MET\n");
    }

    printf("+==============================================================+\n");
}

void actuator_destroy(ActuatorCtrl *act) {
    if (!act) return;
    pthread_mutex_destroy(&act->stats_mutex);
    act->sensor = NULL;
}

void actuator_set_ipc_connection(ActuatorCtrl *act, int coid)
{
    if (act != NULL) act->ipc_coid = coid;
}
