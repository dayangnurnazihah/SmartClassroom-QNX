#ifndef STRESS_FAULT_H
#define STRESS_FAULT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>

#include "ipc_protocol.h"

typedef struct {
    atomic_bool running;
    pthread_t *threads;
    unsigned thread_count;
    int priority;
} StressLoad;

typedef enum {
    FAULT_BAD_AUTH,
    FAULT_BAD_CHECKSUM,
    FAULT_MALFORMED
} FaultMode;

typedef struct {
    const char *mode;
    double latency_ms;
    int broker_status;
    unsigned packets_sent;
    unsigned packets_received;
    unsigned broker_rejections;
    unsigned errors;
} FaultResult;

typedef struct {
    FILE *file;
} TestCsvLog;

int stress_load_start(StressLoad *load, unsigned thread_count, int priority);
void stress_load_stop(StressLoad *load);
int fault_inject(int coid, FaultMode mode, uint32_t sequence,
                 FaultResult *result);
int test_csv_open(TestCsvLog *log, const char *path);
void test_csv_record(TestCsvLog *log, const char *mode, double latency_ms,
                     uint64_t packets_sent, uint64_t packets_received,
                     uint64_t broker_rejections, uint64_t errors);
void test_csv_close(TestCsvLog *log);

#endif
