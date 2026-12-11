
/* SmartClassroom integration process.
 * Starts the independent security broker and telemetry consumer, then runs
 * sensor sampling, actuator control, watchdog and event-receiver threads.
 */
#include "sensor_node.h"
#include "actuator_ctrl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <sched.h>
#include <sys/netmgr.h>
#include <sys/dispatch.h>
#include <sys/wait.h>
#include <process.h>
#include <signal.h>
#include <time.h>
#include "ipc_protocol.h"

#define TOTAL_RELEASES 40
#define EVENT_STOP (_PULSE_CODE_MINAVAIL + 42)

typedef struct {
    ActuatorCtrl *act;
    int chid;
    atomic_int senders_done;
    unsigned anomaly, invalid, liveness, timeout;
    int failed;
} EventReceiver;


static pid_t start_sibling_process(const char *main_path, const char *program_name)
{
    char executable_path[1024];
    const char *slash = main_path ? strrchr(main_path, '/') : NULL;
    int written;

    if (program_name == NULL || program_name[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    if (slash != NULL) {
        size_t directory_length = (size_t)(slash - main_path + 1);
        if (directory_length + strlen(program_name) + 1U > sizeof(executable_path)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(executable_path, main_path, directory_length);
        strcpy(executable_path + directory_length, program_name);
    } else {
        written = snprintf(executable_path, sizeof(executable_path),
                           "./%s", program_name);
        if (written < 0 || (size_t)written >= sizeof(executable_path)) {
            errno = ENAMETOOLONG;
            return -1;
        }
    }

    pid_t pid = spawnl(P_NOWAIT, executable_path,
                       program_name, (char *)NULL);
    if (pid == -1)
        fprintf(stderr, "[PROCESS] failed to launch %s: %s\n",
                program_name, strerror(errno));
    else
        printf("[PROCESS] started %s (pid=%d)\n", program_name, (int)pid);
    return pid;
}

static int wait_for_process(pid_t pid, unsigned timeout_ms, int *status)
{
    struct timespec start, now, pause_time = { .tv_sec = 0, .tv_nsec = 20000000L };
    if (clock_gettime(CLOCK_MONOTONIC, &start) == -1) return -1;

    for (;;) {
        pid_t result = waitpid(pid, status, WNOHANG);
        if (result == pid) return 0;
        if (result == -1) {
            if (errno == EINTR) continue;
            if (errno == ECHILD) return 0;
            return -1;
        }
        if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) return -1;
        double elapsed = (double)(now.tv_sec - start.tv_sec) * 1000.0 +
                         (double)(now.tv_nsec - start.tv_nsec) / 1000000.0;
        if (elapsed >= (double)timeout_ms) return 1;
        (void)nanosleep(&pause_time, NULL);
    }
}

static void terminate_and_reap(pid_t pid)
{
    int status = 0;
    if (pid <= 0) return;
    (void)kill(pid, SIGTERM);
    int result = wait_for_process(pid, 1000U, &status);
    if (result == 1) {
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
    }
}

static int connect_ipc_broker(void)
{
    const struct timespec pause_time = { .tv_sec = 0, .tv_nsec = 100000000L };
    for (int attempt = 0; attempt < 50; ++attempt) {
        int coid = name_open(IPC_SERVER_NAME, 0);
        if (coid != -1) return coid;
        nanosleep(&pause_time, NULL);
    }
    fprintf(stderr, "[IPC] broker did not register name '%s'\n", IPC_SERVER_NAME);
    return -1;
}

static int send_ipc_control(int coid, uint32_t sequence,
                            uint16_t type, const IPCHealthReport *health)
{
    IPCMessage message;
    IPCResponse response;
    memset(&message, 0, sizeof(message));
    memset(&response, 0, sizeof(response));
    message.message_type = type;
    message.version = IPC_PROTOCOL_VERSION;
    message.sequence_number = sequence;
    message.auth_token = IPC_AUTH_TOKEN;
    if (health != NULL) message.payload.health = *health;
    ipc_prepare_message(&message);
    if (MsgSend(coid, &message, sizeof(message),
                &response, sizeof(response)) == -1) {
        perror("[IPC] control MsgSend");
        return -1;
    }
    return (response.message_type == type &&
            response.version == IPC_PROTOCOL_VERSION &&
            response.sequence_number == sequence &&
            response.status == IPC_STATUS_OK) ? 0 : -1;
}

static int wait_for_telemetry_consumer(int coid, uint32_t *sequence)
{
    const struct timespec pause_time = { .tv_sec = 0, .tv_nsec = 50000000L };

    for (int attempt = 0; attempt < 100; ++attempt) {
        IPCMessage request;
        IPCResponse response;
        memset(&request, 0, sizeof(request));
        memset(&response, 0, sizeof(response));
        request.message_type = IPC_MSG_GET_STATUS;
        request.version = IPC_PROTOCOL_VERSION;
        request.sequence_number = ++(*sequence);
        request.auth_token = IPC_AUTH_TOKEN;
        ipc_prepare_message(&request);

        if (MsgSend(coid, &request, sizeof(request),
                    &response, sizeof(response)) == 0 &&
            response.message_type == IPC_MSG_GET_STATUS &&
            response.version == IPC_PROTOCOL_VERSION &&
            response.sequence_number == request.sequence_number &&
            response.status == IPC_STATUS_OK &&
            response.telemetry_consumer_ready != 0U) {
            printf("[IPC] telemetry consumer handshake completed\n");
            return 0;
        }
        (void)nanosleep(&pause_time, NULL);
    }

    fprintf(stderr, "[IPC] telemetry consumer did not become ready\n");
    return -1;
}

static void print_header(RunMode mode, int faults)
{
    printf("\n");
    printf("+--------------------------------------------------------------+\n");
    printf("|                 SMART CLASSROOM MONITORING                   |\n");
    printf("|              Real-Time Environment Control Demo              |\n");
    printf("+--------------------------------------------------------------+\n");
    printf("| Mode           : %-42s |\n",
           mode == MODE_BASELINE ? "BASELINE" : "QNX RESOLVED");
    printf("| Fault injection: %-42s |\n",
           faults ? "ENABLED" : "DISABLED");
    printf("+--------------------------------------------------------------+\n");
    printf("Starting system services...\n\n");
}

static void *event_receiver(void *arg)
{
    EventReceiver *r = arg;
    struct sched_param p = { .sched_priority = 10 };

    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &p);
    if (rc) {
        fprintf(stderr, "[EVENT] Scheduling failed: %s\n", strerror(rc));
        goto fail;
    }

    for (;;) {
        struct _pulse pulse;
        uint64_t timeout = UINT64_C(200000000);

        if (TimerTimeout(CLOCK_MONOTONIC,
                         _NTO_TIMEOUT_RECEIVE,
                         NULL, &timeout, NULL) == -1)
            goto fail;

        if (MsgReceivePulse(r->chid, &pulse, sizeof(pulse), NULL) == -1) {
            if (errno == EINTR) continue;
            if (errno == ETIMEDOUT) {
                if (atomic_load(&r->senders_done)) return NULL;
                continue;
            }
            perror("[EVENT] MsgReceivePulse");
            goto fail;
        }

        switch (pulse.code) {
        case EVENT_STOP:
            return NULL;

        case SENSOR_PULSE_ANOMALY:
            r->anomaly++;
            printf("[EVENT] CO2 anomaly detected: %d ppm\n",
                   pulse.value.sival_int);
            break;

        case SENSOR_PULSE_INVALID:
            r->invalid++;
            printf("[EVENT] Invalid sample rejected: #%d\n",
                   pulse.value.sival_int);
            break;

        case WD_PULSE_LIVENESS:
            r->liveness++;
            break;

        case WD_PULSE_TIMEOUT:
            r->timeout++;
            printf("[EVENT] Watchdog timeout: %d ms\n",
                   pulse.value.sival_int);
            break;

        default:
            fprintf(stderr, "[EVENT] Unexpected event: %d\n",
                    pulse.code);
            goto fail;
        }
    }

fail:
    r->failed = 1;
    actuator_request_stop(r->act);
    return NULL;
}

int main(int argc, char **argv)
{
    RunMode mode = MODE_RESOLVED;
    int faults = 0;
    int broker_shutdown_sent = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--baseline"))
            mode = MODE_BASELINE;
        else if (!strcmp(argv[i], "--resolved"))
            mode = MODE_RESOLVED;
        else if (!strcmp(argv[i], "--faults"))
            faults = 1;
        else if (!strcmp(argv[i], "--normal"))
            faults = 0;
        else {
            fprintf(stderr,
                "Usage: %s [--baseline|--resolved] [--normal|--faults]\n",
                argv[0]);
            return EXIT_FAILURE;
        }
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    print_header(mode, faults);

    int chid = -1, coid = -1, ipc_coid = -1;
    pid_t broker_pid = -1, telemetry_pid = -1;
    int sensor_ready = 0, act_ready = 0;
    int telemetry_drained = 0;
    int started = 0, startup_error = 0;
    int exit_code = EXIT_FAILURE;

    SensorNode sensor;
    ActuatorCtrl act;
    pthread_t tids[4];

    EventReceiver receiver = { .act = &act };
    atomic_init(&receiver.senders_done, 0);

    chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY);
    if (chid == -1) {
        perror("ChannelCreate");
        goto cleanup;
    }

    coid = ConnectAttach(ND_LOCAL_NODE, 0, chid,
                         _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        perror("ConnectAttach");
        goto cleanup;
    }

    int rc = sensor_init(&sensor, coid, TOTAL_RELEASES, faults);
    if (rc) {
        fprintf(stderr, "sensor_init: %s\n", strerror(rc));
        goto cleanup;
    }
    sensor_ready = 1;

    rc = actuator_init(&act, &sensor, mode, chid, coid);
    if (rc) {
        fprintf(stderr, "actuator_init: %s\n", strerror(rc));
        goto cleanup;
    }
    act_ready = 1;

    /* The broker and telemetry consumer are independent QNX processes.
     * Start the consumer before sensor production so the bounded broker queue
     * is drained continuously rather than filling after 16 samples. */
    broker_pid = start_sibling_process(argv[0], "ipc_security_broker");
    if (broker_pid == -1) goto cleanup;
    ipc_coid = connect_ipc_broker();
    if (ipc_coid == -1) goto cleanup;

    telemetry_pid = start_sibling_process(argv[0], "telemetry_genai_client");
    if (telemetry_pid == -1) goto cleanup;
    if (wait_for_telemetry_consumer(ipc_coid, &act.ipc_sequence) == -1)
        goto cleanup;

    actuator_set_ipc_connection(&act, ipc_coid);
    printf("[IPC] connected to security broker (%s)\n", IPC_SERVER_NAME);

    receiver.chid = chid;

    void *(*entries[])(void *) = {
        event_receiver, actuator_thread,
        watchdog_thread, sensor_thread
    };

    void *args[] = { &receiver, &act, &act, &sensor };

    for (int i = 0; i < 4; i++) {
        rc = pthread_create(&tids[i], NULL, entries[i], args[i]);
        if (rc) {
            fprintf(stderr, "pthread_create #%d: %s\n",
                    i, strerror(rc));
            startup_error = 1;
            actuator_request_stop(&act);
            break;
        }
        started++;
    }

    for (int i = started - 1; i >= 1; i--) {
        rc = pthread_join(tids[i], NULL);
        if (rc) {
            fprintf(stderr, "pthread_join: %s\n", strerror(rc));
            return EXIT_FAILURE;
        }
    }

    if (started) {
        atomic_store(&receiver.senders_done, 1);

        if (MsgSendPulse(coid, SENSOR_PULSE_PRIORITY,
                         EVENT_STOP, 0) == -1) {
            perror("event STOP pulse");
            startup_error = 1;
        }

        rc = pthread_join(tids[0], NULL);
        if (rc) {
            fprintf(stderr, "receiver join: %s\n", strerror(rc));
            return EXIT_FAILURE;
        }
    }

    /* Publish final health counters after producer and consumer have stopped. */
    {
        IPCHealthReport health;
        memset(&health, 0, sizeof(health));
        health.generated_readings = sensor.stats.generated;
        health.processed_readings = act.stats.processed;
        health.dropped_readings = sensor.stats.dropped +
                                  sensor.stats.discarded_on_stop +
                                  act.stats.discarded_after_pop;
        health.deadline_misses = sensor.stats.deadline_misses +
                                 act.stats.deadline_misses +
                                 act.stats.watchdog_deadline_misses;
        health.max_execution_ns = (uint64_t)(act.stats.max_exec_ms * 1000000.0);
        health.max_response_ns = (uint64_t)(act.stats.max_response_ms * 1000000.0);
        if (ipc_coid != -1 && send_ipc_control(ipc_coid, ++act.ipc_sequence,
                IPC_MSG_HEALTH_REPORT, &health) == 0)
            printf("[IPC] final health report accepted by broker\n");
        else
            startup_error = 1;
    }

    sensor_print_summary(&sensor);
    actuator_print_summary(&act);

    printf("\n+---------------------- EVENT SUMMARY -------------------------+\n");
    printf("| Anomaly events : %-43u |\n", receiver.anomaly);
    printf("| Invalid events : %-43u |\n", receiver.invalid);
    printf("| Liveness events: %-43u |\n", receiver.liveness);
    printf("| Timeout events : %-43u |\n", receiver.timeout);
    printf("+--------------------------------------------------------------+\n");

    const SensorStats *s = &sensor.stats;
    const ActuatorStats *a = &act.stats;

    int balanced = s->published ==
        a->processed + s->dropped + sensor.count +
        s->discarded_on_stop + a->discarded_after_pop;

    int pass = !startup_error && !receiver.failed &&
        !sensor.failed && !s->pulse_errors && !a->pulse_errors &&
        !a->ipc_errors && !a->ipc_rejections &&
        !s->dropped && balanced && !sensor.count &&
        receiver.anomaly == s->anomaly_pulses &&
        receiver.invalid == s->invalid_pulses;

    if (faults) {
        pass = pass && a->timeouts == 1 &&
            receiver.timeout == 1 && sensor.stop_requested &&
            s->releases < TOTAL_RELEASES &&
            receiver.anomaly == 1 && receiver.invalid == 1 &&
            act.ventilation && act.warning;
    } else {
        pass = pass && !atomic_load(&act.failed) &&
            !a->timeouts && !receiver.timeout &&
            !sensor.stop_requested &&
            s->releases == TOTAL_RELEASES &&
            s->generated == TOTAL_RELEASES &&
            s->published == TOTAL_RELEASES &&
            a->processed == TOTAL_RELEASES &&
            !s->rejected && !s->skipped;
    }

    int timing = !s->deadline_misses && !s->budget_overruns &&
        !a->deadline_misses && !a->budget_overruns &&
        !a->watchdog_deadline_misses && !a->watchdog_budget_overruns;

    printf("\n");
    printf("+--------------------------------------------------------------+\n");
    printf("|                    INTEGRATION TEST RESULT                   |\n");
    printf("+--------------------------------------------------------------+\n");
    printf("| Reading accounting : %-39s |\n",
           balanced ? "BALANCED" : "FAILED");
    printf("| Functional test    : %-39s |\n",
           pass ? "PASS" : "FAIL");
    printf("| Timing targets     : %-39s |\n",
           timing ? "MET" : "MISSED");
    printf("+--------------------------------------------------------------+\n");

    printf("Note: Measured timing is not a formal WCET guarantee.\n");
    printf("Contention comparison: run concurrency_demo separately.\n");

    exit_code = pass && timing ? EXIT_SUCCESS : EXIT_FAILURE;

cleanup:
    if (ipc_coid != -1) {
        if (send_ipc_control(ipc_coid, ++act.ipc_sequence,
                IPC_MSG_SHUTDOWN, NULL) == 0) {
            printf("[IPC] broker shutdown requested; telemetry drain started\n");
            broker_shutdown_sent = 1;
        } else {
            fprintf(stderr, "[IPC] broker shutdown request failed\n");
        }
        (void)name_close(ipc_coid);
        ipc_coid = -1;
    }

    if (telemetry_pid > 0) {
        int child_status = 0;
        if (!broker_shutdown_sent)
            (void)kill(telemetry_pid, SIGTERM);
        int wait_result = wait_for_process(telemetry_pid, 5000U, &child_status);
        if (wait_result == 1) {
            fprintf(stderr, "[PROCESS] telemetry consumer drain timed out; terminating\n");
            terminate_and_reap(telemetry_pid);
            startup_error = 1;
            exit_code = EXIT_FAILURE;
        } else if (wait_result == -1 ||
                   !WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0) {
            fprintf(stderr, "[PROCESS] telemetry consumer exited unsuccessfully\n");
            startup_error = 1;
            exit_code = EXIT_FAILURE;
        } else {
            printf("[PROCESS] telemetry consumer exited cleanly\n");
            telemetry_drained = 1;
        }
        if (wait_result == -1) terminate_and_reap(telemetry_pid);
        telemetry_pid = -1;
    }

    if (broker_pid > 0) {
        int child_status = 0;
        if (!broker_shutdown_sent || startup_error || !telemetry_drained)
            (void)kill(broker_pid, SIGTERM);
        int wait_result = wait_for_process(broker_pid, 2000U, &child_status);
        if (wait_result == 1) {
            fprintf(stderr, "[PROCESS] broker did not stop; forcing termination\n");
            terminate_and_reap(broker_pid);
            startup_error = 1;
            exit_code = EXIT_FAILURE;
        } else if (wait_result == -1 ||
                   !WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0) {
            fprintf(stderr, "[PROCESS] broker exited unsuccessfully\n");
            if (wait_result == -1) terminate_and_reap(broker_pid);
            startup_error = 1;
            exit_code = EXIT_FAILURE;
        } else {
            printf("[PROCESS] security broker exited cleanly\n");
        }
        broker_pid = -1;
    }

    if (startup_error) exit_code = EXIT_FAILURE;
    if (act_ready) actuator_destroy(&act);
    if (sensor_ready) sensor_destroy(&sensor);
    if (coid != -1) ConnectDetach(coid);
    if (chid != -1) ChannelDestroy(chid);

    return exit_code;
}
