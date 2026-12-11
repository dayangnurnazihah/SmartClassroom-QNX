#include "host_bridge.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define ALERT_TEMP_C 30
#define ALERT_CO2_PPM 1400
#define ALERT_OCCUPANCY 40

void host_bridge_aggregate_init(TelemetryAggregate *a)
{
    if (a == NULL) return;
    memset(a, 0, sizeof(*a));
    a->last_broker_status = IPC_STATUS_OK;
    (void)snprintf(a->last_mode, sizeof(a->last_mode), "startup");
}

void host_bridge_record_telemetry(TelemetryAggregate *a,
                                  const IPCTelemetry *t)
{
    if (a == NULL || t == NULL) return;

    a->latest = *t;
    a->has_reading = 1;
    if (a->sample_count == 0U) {
        a->min_temperature = a->max_temperature = t->temperature;
        a->min_co2 = a->max_co2 = t->co2;
    } else {
        if (t->temperature < a->min_temperature) a->min_temperature = t->temperature;
        if (t->temperature > a->max_temperature) a->max_temperature = t->temperature;
        if (t->co2 < a->min_co2) a->min_co2 = t->co2;
        if (t->co2 > a->max_co2) a->max_co2 = t->co2;
    }
    ++a->sample_count;
    a->temperature_sum += t->temperature;
    a->co2_sum += t->co2;

    if (t->anomaly != 0U)
        a->fault_flags |= TELEMETRY_FAULT_SENSOR_ANOMALY;
    else
        a->fault_flags &= ~TELEMETRY_FAULT_SENSOR_ANOMALY;
}

void host_bridge_record_exchange(TelemetryAggregate *a,
                                 const char *mode,
                                 double latency_ms,
                                 int status,
                                 int sent,
                                 int received,
                                 int injected)
{
    if (a == NULL) return;
    if (sent) ++a->packets_sent;
    if (received) ++a->packets_received;
    if (sent || received) {
        a->last_latency_ms = latency_ms;
        a->latency_sum_ms += latency_ms;
        if (latency_ms > a->max_latency_ms) a->max_latency_ms = latency_ms;
    }
    a->last_broker_status = status;
    if (status != IPC_STATUS_OK && status != IPC_STATUS_NO_DATA &&
        status != IPC_STATUS_SHUTTING_DOWN) {
        ++a->broker_rejections;
        a->fault_flags |= TELEMETRY_FAULT_BROKER_REJECT;
        if (status == IPC_STATUS_CHECKSUM_FAILED) {
            ++a->integrity_rejections;
            a->fault_flags |= TELEMETRY_FAULT_INTEGRITY;
        }
    }
    if (injected) ++a->injected_faults;
    if (mode != NULL)
        (void)snprintf(a->last_mode, sizeof(a->last_mode), "%s", mode);
}

void host_bridge_record_transport_error(TelemetryAggregate *a)
{
    if (a == NULL) return;
    ++a->transport_errors;
    a->fault_flags |= TELEMETRY_FAULT_TRANSPORT;
}

int host_bridge_format_json(const TelemetryAggregate *a,
                            char *buffer, size_t capacity)
{
    struct timespec now;
    struct tm time_parts;
    char timestamp[40];
    double average_temperature = 0.0;
    double average_co2 = 0.0;
    double average_latency = 0.0;
    uint64_t exchanges;
    int written;

    if (a == NULL || buffer == NULL || capacity == 0U) return -1;
    if (clock_gettime(CLOCK_REALTIME, &now) == -1) return -1;
    if (localtime_r(&now.tv_sec, &time_parts) == NULL) return -1;
    if (strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S%z",
                 &time_parts) == 0U) return -1;

    if (a->sample_count > 0U) {
        average_temperature = (double)a->temperature_sum / (double)a->sample_count;
        average_co2 = (double)a->co2_sum / (double)a->sample_count;
    }
    exchanges = a->packets_received;
    if (exchanges > 0U)
        average_latency = a->latency_sum_ms / (double)exchanges;

    written = snprintf(
        buffer, capacity,
        "{\"timestamp\":\"%s\",\"has_reading\":%s,"
        "\"reading\":{\"sequence\":%u,\"temperature_c\":%d,"
        "\"co2_ppm\":%d,\"occupancy\":%d,\"fan_on\":%s,"
        "\"alarm_on\":%s,\"sensor_anomaly\":%s,\"fault_flags\":%u},"
        "\"aggregate\":{\"samples\":%llu,\"avg_temperature_c\":%.2f,"
        "\"min_temperature_c\":%d,\"max_temperature_c\":%d,"
        "\"avg_co2_ppm\":%.2f,\"min_co2_ppm\":%d,\"max_co2_ppm\":%d},"
        "\"ipc\":{\"last_latency_ms\":%.3f,\"avg_latency_ms\":%.3f,"
        "\"max_latency_ms\":%.3f,\"packets_sent\":%llu,"
        "\"packets_received\":%llu,\"broker_rejections\":%llu,"
        "\"integrity_rejections\":%llu,\"transport_errors\":%llu,"
        "\"injected_faults\":%llu,\"last_status\":%d,\"last_mode\":\"%s\"},"
        "\"alerts\":{\"high_temperature\":%s,\"high_co2\":%s,"
        "\"occupancy_limit\":%s,\"sensor_anomaly\":%s,"
        "\"broker_rejection\":%s}}",
        timestamp, a->has_reading ? "true" : "false",
        a->latest.reading_id, a->latest.temperature, a->latest.co2,
        a->latest.occupancy,
        a->latest.actuator.ventilation_on ? "true" : "false",
        a->latest.actuator.warning_active ? "true" : "false",
        a->latest.anomaly ? "true" : "false", a->fault_flags,
        (unsigned long long)a->sample_count, average_temperature,
        a->min_temperature, a->max_temperature, average_co2,
        a->min_co2, a->max_co2, a->last_latency_ms, average_latency,
        a->max_latency_ms, (unsigned long long)a->packets_sent,
        (unsigned long long)a->packets_received,
        (unsigned long long)a->broker_rejections,
        (unsigned long long)a->integrity_rejections,
        (unsigned long long)a->transport_errors,
        (unsigned long long)a->injected_faults, a->last_broker_status,
        a->last_mode,
        (a->has_reading && a->latest.temperature >= ALERT_TEMP_C) ? "true" : "false",
        (a->has_reading && a->latest.co2 >= ALERT_CO2_PPM) ? "true" : "false",
        (a->has_reading && a->latest.occupancy >= ALERT_OCCUPANCY) ? "true" : "false",
        (a->has_reading && a->latest.anomaly) ? "true" : "false",
        (a->fault_flags & TELEMETRY_FAULT_BROKER_REJECT) ? "true" : "false");

    if (written < 0 || (size_t)written >= capacity) return -1;
    return written;
}

int host_bridge_open(HostBridge *bridge, const char *host, uint16_t port)
{
    if (bridge == NULL || host == NULL || port == 0U) {
        errno = EINVAL;
        return -1;
    }
    memset(bridge, 0, sizeof(*bridge));
    bridge->socket_fd = -1;
    bridge->socket_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (bridge->socket_fd == -1) return -1;

    bridge->destination.sin_family = AF_INET;
    bridge->destination.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &bridge->destination.sin_addr) != 1) {
        int saved_errno = errno != 0 ? errno : EINVAL;
        close(bridge->socket_fd);
        bridge->socket_fd = -1;
        errno = saved_errno;
        return -1;
    }
    return 0;
}

int host_bridge_send(HostBridge *bridge, const char *json)
{
    size_t length;
    ssize_t sent;
    if (bridge == NULL || bridge->socket_fd < 0 || json == NULL) {
        errno = EINVAL;
        return -1;
    }
    length = strlen(json);
    sent = sendto(bridge->socket_fd, json, length, 0,
                  (const struct sockaddr *)&bridge->destination,
                  sizeof(bridge->destination));
    return sent == (ssize_t)length ? 0 : -1;
}

void host_bridge_close(HostBridge *bridge)
{
    if (bridge != NULL && bridge->socket_fd >= 0) {
        (void)close(bridge->socket_fd);
        bridge->socket_fd = -1;
    }
}
