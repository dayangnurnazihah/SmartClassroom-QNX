#ifndef TELEMETRY_CLIENT_H
#define TELEMETRY_CLIENT_H

#include <stdint.h>

#define TELEMETRY_DEFAULT_HOST "192.168.56.1"
#define TELEMETRY_DEFAULT_PORT 5005U
#define TELEMETRY_POLL_MS 100U

typedef struct {
    const char *host;
    uint16_t port;
    unsigned stress_threads;
    int stress_priority;
    int mock;
    int inject_bad_auth;
    int inject_bad_checksum;
    int inject_malformed;
    int inject_disconnect;
} TelemetryOptions;

#endif
