/* =====================================================================
 * SmartClassroom.c - Main Integration File
 * Member 2 (Actuator Lead) Integration
 * Member 1 remains a separate production module; tests have separate main().
 * ===================================================================== */
#include "sensor_node.h"
#include "actuator_ctrl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <sched.h>
#include <sys/netmgr.h>

#define TOTAL_RELEASES 40
#define EVENT_STOP (_PULSE_CODE_MINAVAIL + 42)

typedef struct {
    ActuatorCtrl *act;
    int chid;
    atomic_int senders_done;
    unsigned anomaly, invalid, liveness, timeout;
    int failed;
} EventReceiver;

/* This receiver observes events; it never consumes the sensor ring buffer.
 * All senders use the same pulse priority, so STOP follows their pulses. */
static void *event_receiver(void *arg) {
    EventReceiver *r = arg;
    struct sched_param p = { .sched_priority = 10 };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &p);
    if (rc) { fprintf(stderr, "event receiver scheduling: %s\n", strerror(rc)); goto fail; }
    for (;;) {
        struct _pulse pulse;
        uint64_t timeout = UINT64_C(200000000);
        if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &timeout, NULL) == -1)
            goto fail;
        if (MsgReceivePulse(r->chid, &pulse, sizeof(pulse), NULL) == -1) {
            if (errno == EINTR) continue;
            if (errno == ETIMEDOUT) {
                if (atomic_load(&r->senders_done)) return NULL;
                continue;
            }
            perror("event MsgReceivePulse"); goto fail;
        }
        switch (pulse.code) {
        case EVENT_STOP: return NULL;
        case SENSOR_PULSE_ANOMALY:
            r->anomaly++;
            printf("[EVENT] CO2 anomaly: raw=%d ppm\n", pulse.value.sival_int);
            break;
        case SENSOR_PULSE_INVALID:
            r->invalid++;
            printf("[EVENT] Rejected sample #%d\n", pulse.value.sival_int);
            break;
        case WD_PULSE_LIVENESS: r->liveness++; break;
        case WD_PULSE_TIMEOUT:
            r->timeout++;
            printf("[EVENT] Watchdog timeout received: age=%d ms\n", pulse.value.sival_int);
            break;
        default:
            fprintf(stderr, "Unexpected event code %d\n", pulse.code); goto fail;
        }
    }
fail:
    r->failed = 1;
    actuator_request_stop(r->act);
    return NULL;
}

int main(int argc, char **argv) {
    RunMode mode = MODE_RESOLVED;
    int faults = 0; /* Normal operation is the default; faults are explicit. */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--baseline")) mode = MODE_BASELINE;
        else if (!strcmp(argv[i], "--resolved")) mode = MODE_RESOLVED;
        else if (!strcmp(argv[i], "--faults")) faults = 1;
        else if (!strcmp(argv[i], "--normal")) faults = 0;
        else {
            fprintf(stderr, "Usage: %s [--baseline|--resolved] [--normal|--faults]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("SmartClassroom | Integration Mode: %s | faults=%s\n",
           mode == MODE_BASELINE ? "BASELINE" : "RESOLVED", faults ? "ON" : "OFF");
    printf("Baseline/resolution contention evidence: run the separate concurrency_demo.\n");

    int chid = -1, coid = -1, sensor_ready = 0, act_ready = 0;
    int started = 0, startup_error = 0, exit_code = EXIT_FAILURE;
    SensorNode sensor;
    ActuatorCtrl act;
    pthread_t tids[4];
    EventReceiver receiver = { .act = &act };
    atomic_init(&receiver.senders_done, 0);
    chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY);
    if (chid == -1) { perror("ChannelCreate"); goto cleanup; }
    coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) { perror("ConnectAttach"); goto cleanup; }
    int rc = sensor_init(&sensor, coid, TOTAL_RELEASES, faults);
    if (rc) { fprintf(stderr, "sensor_init: %s\n", strerror(rc)); goto cleanup; }
    sensor_ready = 1;
    rc = actuator_init(&act, &sensor, mode, chid, coid);
    if (rc) { fprintf(stderr, "actuator_init: %s\n", strerror(rc)); goto cleanup; }
    act_ready = 1;
    receiver.chid = chid;
    void *(*entries[])(void *) = { event_receiver, actuator_thread, watchdog_thread, sensor_thread };
    void *args[] = { &receiver, &act, &act, &sensor };
    for (int i = 0; i < 4; i++) {
        rc = pthread_create(&tids[i], NULL, entries[i], args[i]);
        if (rc) {
            fprintf(stderr, "pthread_create #%d: %s\n", i, strerror(rc));
            startup_error = 1;
            actuator_request_stop(&act);
            break;
        }
        started++;
    }
    /* Join the producer and both control workers before draining events. */
    for (int i = started - 1; i >= 1; i--) {
        rc = pthread_join(tids[i], NULL);
        if (rc) {
            fprintf(stderr, "pthread_join: %s\n", strerror(rc));
            /* Process exit is safer than destroying resources still in use. */
            return EXIT_FAILURE;
        }
    }
    if (started) {
        atomic_store(&receiver.senders_done, 1);
        if (MsgSendPulse(coid, SENSOR_PULSE_PRIORITY, EVENT_STOP, 0) == -1) {
            perror("event STOP pulse"); startup_error = 1;
            /* Receiver's bounded wait also observes senders_done. */
        }
        rc = pthread_join(tids[0], NULL);
        if (rc) { fprintf(stderr, "receiver join: %s\n", strerror(rc)); return EXIT_FAILURE; }
    }

    sensor_print_summary(&sensor);
    actuator_print_summary(&act);
    printf("Events received: anomaly=%u invalid=%u liveness=%u timeout=%u\n",
           receiver.anomaly, receiver.invalid, receiver.liveness, receiver.timeout);
    const SensorStats *s = &sensor.stats;
    const ActuatorStats *a = &act.stats;
    int balanced = s->published == a->processed + s->dropped + sensor.count +
                                  s->discarded_on_stop + a->discarded_after_pop;
    int pass = !startup_error && !receiver.failed && !sensor.failed &&
               !s->pulse_errors && !a->pulse_errors && !s->dropped && balanced &&
               !sensor.count && receiver.anomaly == s->anomaly_pulses &&
               receiver.invalid == s->invalid_pulses;
    if (faults) {
        pass = pass && a->timeouts == 1 && receiver.timeout == 1 &&
               sensor.stop_requested && s->releases < TOTAL_RELEASES &&
               receiver.anomaly == 1 && receiver.invalid == 1 &&
               act.ventilation && act.warning;
    } else {
        pass = pass && !atomic_load(&act.failed) && !a->timeouts && !receiver.timeout &&
               !sensor.stop_requested && s->releases == TOTAL_RELEASES &&
               s->generated == TOTAL_RELEASES && s->published == TOTAL_RELEASES &&
               a->processed == TOTAL_RELEASES && !s->rejected && !s->skipped;
    }
    int timing = !s->deadline_misses && !s->budget_overruns &&
                 !a->deadline_misses && !a->budget_overruns;
    printf("Reading accounting: %s\n", balanced ? "BALANCED" : "FAILED");
    printf("%s test: %s%s\n", faults ? "Fault-injection" : "Normal-operation",
           pass ? "PASS" : "FAIL", faults ? " (watchdog timeout and fail-safe expected)" : "");
    printf("Measured timing targets: %s (not a WCET guarantee)\n", timing ? "MET" : "MISSED");
    exit_code = pass && timing ? EXIT_SUCCESS : EXIT_FAILURE;
cleanup:
    if (act_ready) actuator_destroy(&act);
    if (sensor_ready) sensor_destroy(&sensor);
    if (coid != -1) ConnectDetach(coid);
    if (chid != -1) ChannelDestroy(chid);
    return exit_code;
}
