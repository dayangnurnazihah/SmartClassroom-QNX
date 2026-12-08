/* MEMBER 2 PRODUCTION MODULE -- Hard Real-Time Actuator & Safety Lead
 * QNX Neutrino SDP 8.0, C/POSIX threads, SCHED_FIFO, PI mutex.
 *
 * Consumes SensorData produced by Member 1 (sensor_node.c) through the
 * blocking API sensor_pop(). Makes hard real-time ventilation/warning
 * decisions, logs WCET and response time, and runs a liveness watchdog.
 *
 * Two run modes:
 *   MODE_RESOLVED : PI mutex, short critical sections (QNX resolution run)
 *   MODE_BASELINE : plain mutex + artificial long hold to force priority
 *                   inversion / unbounded blocking (baseline run)
 */
#include "actuator_ctrl.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sched.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>

/* Watchdog internal pulse codes (private to Member 2) */
#define WD_PULSE_LIVENESS  (_PULSE_CODE_MINAVAIL + 40)
#define WD_PULSE_TIMEOUT   (_PULSE_CODE_MINAVAIL + 41)

static double elapsed_ms(struct timespec a, struct timespec b) {
    return (b.tv_sec - a.tv_sec) * 1000.0 +
           (b.tv_nsec - a.tv_nsec) / 1000000.0;
}

static void update_max(double *max, double v) {
    if (v > *max) *max = v;
}

static void set_fifo(int priority, const char *name) {
    struct sched_param p = { .sched_priority = priority };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &p);
    if (rc != 0) {
        fprintf(stderr, "[%s] pthread_setschedparam: %s\n",
                name, strerror(rc));
        /* Do not exit: baseline runs may deliberately inherit other prio. */
    } else {
        printf("[%s] SCHED_FIFO priority %d\n", name, priority);
    }
}

/* ------------------------------------------------------------------ */
/* Small, bounded "hardware" work for the actuator.                    */
/* Budget: ACTUATOR_BUDGET_MS. Keep it deterministic and short.        */
/* ------------------------------------------------------------------ */
static void apply_actuator(int ventilation, int warning, RunMode mode) {
    /* Simulated device write: a few hundred us of deterministic busy work.
     * In MODE_BASELINE we deliberately hold the lock longer to expose
     * priority inversion (see process_reading). */
    volatile unsigned spin = mode == MODE_BASELINE ? 200000u : 20000u;
    for (volatile unsigned i = 0; i < spin; i++) { }
    if (ventilation) { /* would write GPIO/PWM here */ }
    if (warning)     { /* would raise alarm */           }
}

/* ------------------------------------------------------------------ */
/* Control decision for one reading. Pure function: no locking.        */
/* ------------------------------------------------------------------ */
static void decide(const SensorData *d, int *vent, int *warn) {
    *vent = (d->co2 >= CO2_VENTILATE_PPM) ||
            (d->temperature >= TEMP_VENTILATE_C);
    *warn = (d->co2 >= CO2_WARNING_PPM) || d->anomaly;
}

/* ------------------------------------------------------------------ */
/* Process one reading with timing instrumentation.                    */
/* MODE_BASELINE: hold stats_mutex across apply_actuator() to create   */
/* a long critical section -> if watchdog (lower prio) blocks on this  */
/* mutex it cannot run; if actuator (high prio) waits on it while a    */
/* medium-prio task runs, we get classic priority inversion.           */
/* ------------------------------------------------------------------ */
static void process_reading(ActuatorCtrl *act, const SensorData *d) {
    struct timespec work_start, work_end, block_start, block_end;
    clock_gettime(CLOCK_MONOTONIC, &block_start);

    /* Blocking wait for data happened in sensor_pop() before this call;
     * measure the tail of the wait here for clarity. */
    clock_gettime(CLOCK_MONOTONIC, &block_end);
    double block_ms = elapsed_ms(block_start, block_end);

    int vent = 0, warn = 0;
    decide(d, &vent, &warn);

    clock_gettime(CLOCK_MONOTONIC, &work_start);

    /* Critical section: update shared stats (and in baseline mode, also
     * simulate the actuator device write inside the lock -> long CS).   */
    pthread_mutex_lock(&act->stats_mutex);

    if (act->mode == MODE_BASELINE) {
        /* Long hold: exposes inversion when watchdog contends. */
        struct timespec hold_start, hold_end;
        clock_gettime(CLOCK_MONOTONIC, &hold_start);
        do {
            usleep(1000); /* 1 ms chunks: simulates slow device driver */
            clock_gettime(CLOCK_MONOTONIC, &hold_end);
        } while (elapsed_ms(hold_start, hold_end) < 15.0); /* ~15 ms hold */
    }

    apply_actuator(vent, warn, act->mode);

    act->stats.processed++;
    if (vent) act->stats.ventilation_on++;
    if (warn) act->stats.warnings++;

    pthread_mutex_unlock(&act->stats_mutex);

    clock_gettime(CLOCK_MONOTONIC, &work_end);

    double exec_ms     = elapsed_ms(work_start, work_end);
    double response_ms = elapsed_ms(d->timestamp, work_end);

    /* Timing bookkeeping under a SHORT lock (or without, if solo). */
    pthread_mutex_lock(&act->stats_mutex);
    update_max(&act->stats.max_exec_ms, exec_ms);
    update_max(&act->stats.max_response_ms, response_ms);
    update_max(&act->stats.max_block_ms, block_ms);
    if (response_ms > ACTUATOR_DEADLINE_MS) act->stats.deadline_misses++;
    if (exec_ms > ACTUATOR_BUDGET_MS)       act->stats.budget_overruns++;
    pthread_mutex_unlock(&act->stats_mutex);

    /* Human-readable trace (buffered line-buffered by main). */
    printf("[ACTUATOR] #%d T=%d C CO2=%d ppm occ=%d | vent=%s warn=%s\n",
           d->id, d->temperature, d->co2, d->occupancy,
           vent ? "ON" : "OFF", warn ? "YES" : "no");
    printf("[ACTUATOR][TIMING] exec=%.3f ms (budget %.1f) "
           "response=%.3f ms (deadline %.1f) %s\n",
           exec_ms, (double)ACTUATOR_BUDGET_MS,
           response_ms, (double)ACTUATOR_DEADLINE_MS,
           response_ms <= ACTUATOR_DEADLINE_MS ? "MET" : "MISSED");
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
int actuator_init(ActuatorCtrl *act, SensorNode *sensor,
                  RunMode mode, int watchdog_chid, int watchdog_coid) {
    if (!act || !sensor) return EINVAL;
    memset(act, 0, sizeof(*act));
    act->sensor        = sensor;
    act->mode          = mode;
    act->watchdog_chid = watchdog_chid;
    act->watchdog_coid = watchdog_coid;

    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc) return rc;

    /* Priority inheritance: the KEY QNX resolution primitive. Member 1
     * already set PI on the data mutex; here we protect stats with PI too
     * so the watchdog (prio 15) cannot invert the actuator (prio 30).   */
    rc = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
    if (!rc) rc = pthread_mutex_init(&act->stats_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    return rc;
}

/* ------------------------------------------------------------------ */
void *actuator_thread(void *arg) {
    ActuatorCtrl *act = arg;
    set_fifo(ACTUATOR_PRIORITY, "ACTUATOR");

    SensorData d;
    int r;
    while (!act->stop && (r = sensor_pop(act->sensor, &d)) == 1) {
        process_reading(act, &d);
    }
    if (r == -1) {
        fprintf(stderr, "[ACTUATOR] sensor_pop failed; producer died\n");
        act->stop = 1;
    }
    printf("[ACTUATOR] exiting (processed=%u)\n", act->stats.processed);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* WATCHDOG: lowest-prio liveness monitor. If sensor heartbeat exceeds
 * WATCHDOG_TIMEOUT_MS, send a TIMEOUT pulse (and set stop). Under
 * MODE_BASELINE with a plain mutex this thread can be starved -> the
 * timeout fires late, demonstrating the safety hazard.                */
/* ------------------------------------------------------------------ */
void *watchdog_thread(void *arg) {
    ActuatorCtrl *act = arg;
    set_fifo(WATCHDOG_PRIORITY, "WATCHDOG");

    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);

    while (!act->stop) {
        next.tv_nsec += WATCHDOG_PERIOD_MS * 1000000L;
        if (next.tv_nsec >= 1000000000L) {
            next.tv_sec++;
            next.tv_nsec -= 1000000000L;
        }

        /* Sleep until next check (absolute, drift-free). */
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME,
                               &next, NULL) == EINTR) { }

        double age = sensor_heartbeat_age_ms(act->sensor);
        if (age > (double)WATCHDOG_TIMEOUT_MS) {
            printf("[WATCHDOG] TIMEOUT: heartbeat age %.1f ms > %d ms\n",
                   age, WATCHDOG_TIMEOUT_MS);
            if (act->watchdog_coid >= 0) {
                MsgSendPulse(act->watchdog_coid, WATCHDOG_PRIORITY,
                             WD_PULSE_TIMEOUT, (int)age);
            }
            act->stop = 1;   /* Signal main/actuator to unwind. */
            break;
        } else {
            /* Liveness proof pulse (optional, low priority). */
            if (act->watchdog_coid >= 0) {
                MsgSendPulse(act->watchdog_coid, WATCHDOG_PRIORITY,
                             WD_PULSE_LIVENESS, (int)age);
            }
        }
    }
    printf("[WATCHDOG] exiting\n");
    return NULL;
}

/* ------------------------------------------------------------------ */
void actuator_print_summary(const ActuatorCtrl *act) {
    const ActuatorStats *s = &act->stats;
    printf("\n===== MEMBER 2 ACTUATOR / WATCHDOG SUMMARY (%s) =====\n",
           act->mode == MODE_BASELINE ? "BASELINE" : "RESOLVED");
    printf("Readings processed      : %u\n", s->processed);
    printf("Ventilation ON events   : %u\n", s->ventilation_on);
    printf("Warnings raised         : %u\n", s->warnings);
    printf("Max observed WCET       : %.3f ms (budget %.1f)\n",
           s->max_exec_ms, (double)ACTUATOR_BUDGET_MS);
    printf("Max observed response   : %.3f ms (deadline %.1f)\n",
           s->max_response_ms, (double)ACTUATOR_DEADLINE_MS);
    printf("Max observed block time : %.3f ms\n", s->max_block_ms);
    printf("Deadline misses         : %u\n", s->deadline_misses);
    printf("Budget overruns         : %u\n", s->budget_overruns);
    printf("Verdict                 : %s\n",
           (s->deadline_misses || s->budget_overruns)
               ? "NOT SATISFACTORY" : "TIMING TARGETS MET");
}

/* ------------------------------------------------------------------ */
void actuator_destroy(ActuatorCtrl *act) {
    if (!act) return;
    pthread_mutex_destroy(&act->stats_mutex);
    act->sensor = NULL;
}
