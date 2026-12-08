#ifndef HOST_BRIDGE_H
#define HOST_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>

#include "ipc_protocol.h"

#define HOST_BRIDGE_JSON_CAPACITY 2048U

enum {
    TELEMETRY_FAULT_SENSOR_ANOMALY = 1U << 0,
    TELEMETRY_FAULT_BROKER_REJECT = 1U << 1,
    TELEMETRY_FAULT_INTEGRITY = 1U << 2,
    TELEMETRY_FAULT_TRANSPORT = 1U << 3
};

typedef struct {
    IPCTelemetry latest;
    int has_reading;
    uint64_t sample_count;
    int64_t temperature_sum;
    int64_t co2_sum;
    int32_t min_temperature;
    int32_t max_temperature;
    int32_t min_co2;
    int32_t max_co2;
    uint64_t packets_sent;
    uint64_t packets_received;
    uint64_t broker_rejections;
    uint64_t integrity_rejections;
    uint64_t transport_errors;
    uint64_t injected_faults;
    double latency_sum_ms;
    double last_latency_ms;
    double max_latency_ms;
    int32_t last_broker_status;
    uint32_t fault_flags;
    char last_mode[32];
} TelemetryAggregate;

typedef struct {
    int socket_fd;
    struct sockaddr_in destination;
} HostBridge;

void host_bridge_aggregate_init(TelemetryAggregate *aggregate);
void host_bridge_record_telemetry(TelemetryAggregate *aggregate,
                                  const IPCTelemetry *telemetry);
void host_bridge_record_exchange(TelemetryAggregate *aggregate,
                                 const char *mode,
                                 double latency_ms,
                                 int status,
                                 int sent,
                                 int received,
                                 int injected);
void host_bridge_record_transport_error(TelemetryAggregate *aggregate);
int host_bridge_format_json(const TelemetryAggregate *aggregate,
                            char *buffer, size_t capacity);
int host_bridge_open(HostBridge *bridge, const char *host, uint16_t port);
int host_bridge_send(HostBridge *bridge, const char *json);
void host_bridge_close(HostBridge *bridge);

#endif
