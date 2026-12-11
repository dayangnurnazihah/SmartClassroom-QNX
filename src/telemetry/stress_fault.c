#include "stress_fault.h"

#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    atomic_bool *running;
    unsigned worker_id;
} WorkerContext;

static double elapsed_ms(struct timespec start, struct timespec end)
{
    return (double)(end.tv_sec - start.tv_sec) * 1000.0 +
           (double)(end.tv_nsec - start.tv_nsec) / 1000000.0;
}

static void *stress_worker(void *argument)
{
    WorkerContext *context = (WorkerContext *)argument;
    atomic_bool *running = context->running;
    volatile uint32_t value = context->worker_id + 1U;
    struct timespec rest = { 0, 2000000L };
    free(context);

    while (atomic_load(running)) {
        unsigned i;
        for (i = 0U; i < 500000U; ++i)
            value = value * 1664525U + 1013904223U;
        (void)nanosleep(&rest, NULL);
    }
    return (void *)(uintptr_t)(value & 1U);
}

static int create_worker(StressLoad *load, unsigned index,
                         pthread_attr_t *fifo_attribute)
{
    WorkerContext *context = malloc(sizeof(*context));
    int rc;
    if (context == NULL) return ENOMEM;
    context->running = &load->running;
    context->worker_id = index;

    rc = pthread_create(&load->threads[index], fifo_attribute,
                        stress_worker, context);
    if (rc == EPERM) {
        fprintf(stderr, "[STRESS] priority %d not permitted; worker %u uses inherited scheduling\n",
                load->priority, index);
        rc = pthread_create(&load->threads[index], NULL,
                            stress_worker, context);
    }
    if (rc != 0) free(context);
    return rc;
}

int stress_load_start(StressLoad *load, unsigned thread_count, int priority)
{
    pthread_attr_t attribute;
    struct sched_param scheduling;
    unsigned i;
    int rc;

    if (load == NULL) return EINVAL;
    memset(load, 0, sizeof(*load));
    atomic_init(&load->running, false);
    if (thread_count == 0U) return 0;

    if (priority < sched_get_priority_min(SCHED_RR) ||
        priority > sched_get_priority_max(SCHED_RR)) return EINVAL;

    load->threads = calloc(thread_count, sizeof(*load->threads));
    if (load->threads == NULL) return ENOMEM;
    load->priority = priority;
    atomic_store(&load->running, true);

    rc = pthread_attr_init(&attribute);
    if (rc != 0) goto fail;
    rc = pthread_attr_setinheritsched(&attribute, PTHREAD_EXPLICIT_SCHED);
    if (rc == 0) rc = pthread_attr_setschedpolicy(&attribute, SCHED_RR);
    memset(&scheduling, 0, sizeof(scheduling));
    scheduling.sched_priority = priority;
    if (rc == 0) rc = pthread_attr_setschedparam(&attribute, &scheduling);
    if (rc != 0) {
        (void)pthread_attr_destroy(&attribute);
        goto fail;
    }

    for (i = 0U; i < thread_count; ++i) {
        rc = create_worker(load, i, &attribute);
        if (rc != 0) {
            goto fail_started;
        }
        ++load->thread_count;
    }
    (void)pthread_attr_destroy(&attribute);
    printf("[STRESS] started %u worker(s) at requested SCHED_RR priority %d\n",
           load->thread_count, priority);
    return 0;

fail_started:
    (void)pthread_attr_destroy(&attribute);
fail:
    atomic_store(&load->running, false);
    for (i = 0U; i < load->thread_count; ++i)
        (void)pthread_join(load->threads[i], NULL);
    free(load->threads);
    load->threads = NULL;
    load->thread_count = 0U;
    return rc;
}

void stress_load_stop(StressLoad *load)
{
    unsigned i;
    if (load == NULL) return;
    atomic_store(&load->running, false);
    for (i = 0U; i < load->thread_count; ++i)
        (void)pthread_join(load->threads[i], NULL);
    free(load->threads);
    load->threads = NULL;
    load->thread_count = 0U;
}

static void initialize_request(IPCMessage *message, uint16_t type,
                               uint32_t sequence)
{
    memset(message, 0, sizeof(*message));
    message->message_type = type;
    message->version = IPC_PROTOCOL_VERSION;
    message->sequence_number = sequence;
    message->auth_token = IPC_AUTH_TOKEN;
}

int fault_inject(int coid, FaultMode mode, uint32_t sequence,
                 FaultResult *result)
{
    IPCMessage request;
    IPCResponse response;
    struct timespec start, end;
    size_t request_size = sizeof(request);
    int send_result;

    if (coid < 0 || result == NULL) return EINVAL;
    memset(result, 0, sizeof(*result));
    memset(&response, 0, sizeof(response));
    initialize_request(&request, IPC_MSG_GET_TELEMETRY, sequence);

    switch (mode) {
    case FAULT_BAD_AUTH:
        result->mode = "inject-bad-auth";
        request.auth_token = 0U;
        ipc_prepare_message(&request);
        break;
    case FAULT_BAD_CHECKSUM:
        result->mode = "inject-bad-checksum";
        ipc_prepare_message(&request);
        request.checksum ^= 1U;
        break;
    case FAULT_MALFORMED:
        result->mode = "inject-malformed";
        ipc_prepare_message(&request);
        request_size = sizeof(request) - sizeof(request.event);
        break;
    default:
        return EINVAL;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &start) == -1) return errno;
    result->packets_sent = 1U;
    send_result = MsgSend(coid, &request, request_size,
                          &response, sizeof(response));
    if (clock_gettime(CLOCK_MONOTONIC, &end) == -1) return errno;
    result->latency_ms = elapsed_ms(start, end);

    if (send_result == -1) {
        result->errors = 1U;
        return errno;
    }
    result->packets_received = 1U;
    result->broker_status = response.status;
    if (response.status != IPC_STATUS_OK) result->broker_rejections = 1U;
    return 0;
}

int test_csv_open(TestCsvLog *log, const char *path)
{
    if (log == NULL || path == NULL) return EINVAL;
    log->file = fopen(path, "w");
    if (log->file == NULL) return errno;
    fprintf(log->file,
            "timestamp,mode,ipc_latency_ms,packets_sent,packets_received,broker_rejections,errors\n");
    (void)fflush(log->file);
    return 0;
}

void test_csv_record(TestCsvLog *log, const char *mode, double latency_ms,
                     uint64_t packets_sent, uint64_t packets_received,
                     uint64_t broker_rejections, uint64_t errors)
{
    struct timespec now;
    struct tm time_parts;
    char timestamp[40];
    if (log == NULL || log->file == NULL || mode == NULL) return;
    if (clock_gettime(CLOCK_REALTIME, &now) == -1 ||
        localtime_r(&now.tv_sec, &time_parts) == NULL ||
        strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S%z",
                 &time_parts) == 0U)
        (void)snprintf(timestamp, sizeof(timestamp), "unknown");
    fprintf(log->file, "%s,%s,%.3f,%llu,%llu,%llu,%llu\n",
            timestamp, mode, latency_ms,
            (unsigned long long)packets_sent,
            (unsigned long long)packets_received,
            (unsigned long long)broker_rejections,
            (unsigned long long)errors);
    (void)fflush(log->file);
}

void test_csv_close(TestCsvLog *log)
{
    if (log != NULL && log->file != NULL) {
        (void)fclose(log->file);
        log->file = NULL;
    }
}
