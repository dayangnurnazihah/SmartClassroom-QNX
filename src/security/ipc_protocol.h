#ifndef IPC_PROTOCOL_H
#define IPC_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>
#include <sys/neutrino.h>

#define IPC_PROTOCOL_VERSION 1U
#define IPC_SERVER_NAME "smartclassroom_broker"
#define IPC_AUTH_TOKEN 0x53434C53U
#define IPC_QUEUE_CAPACITY 16U
#define IPC_MAX_CLIENTS 16U

typedef enum {
    IPC_MSG_TELEMETRY = 1,
    IPC_MSG_HEALTH_REPORT,
    IPC_MSG_SUBSCRIBE_EVENTS,
    IPC_MSG_GET_TELEMETRY,
    IPC_MSG_SHUTDOWN,
    IPC_MSG_TELEMETRY_READY,
    IPC_MSG_DRAIN_COMPLETE,
    IPC_MSG_GET_STATUS
} IPCMessageType;

typedef enum {
    IPC_STATUS_OK = 0,
    IPC_STATUS_INVALID_TYPE,
    IPC_STATUS_INVALID_VERSION,
    IPC_STATUS_INVALID_DATA,
    IPC_STATUS_AUTH_FAILED,
    IPC_STATUS_CHECKSUM_FAILED,
    IPC_STATUS_SEQUENCE_ERROR,
    IPC_STATUS_QUEUE_FULL,
    IPC_STATUS_NO_DATA,
    IPC_STATUS_INTERNAL_ERROR,
    IPC_STATUS_SHUTTING_DOWN
} IPCStatus;

typedef struct {
    uint8_t ventilation_on;
    uint8_t warning_active;
} IPCActuatorData;

typedef struct {
    uint32_t reading_id;
    int32_t raw_temperature;
    int32_t raw_co2;
    int32_t temperature;
    int32_t co2;
    int32_t occupancy;
    uint8_t anomaly;
    IPCActuatorData actuator;
    uint64_t timestamp_ns;
} IPCTelemetry;

typedef struct {
    uint32_t generated_readings;
    uint32_t processed_readings;
    uint32_t dropped_readings;
    uint32_t deadline_misses;
    uint64_t max_execution_ns;
    uint64_t max_response_ns;
} IPCHealthReport;

typedef struct {
    uint16_t message_type;
    uint16_t version;
    uint32_t sequence_number;
    uint32_t auth_token;
    uint32_t checksum;
    union {
        IPCTelemetry telemetry;
        IPCHealthReport health;
    } payload;

    struct sigevent event;
} IPCMessage;

typedef struct {
    uint16_t message_type;
    uint16_t version;
    uint32_t sequence_number;
    int32_t status;
    uint32_t has_telemetry;
    uint32_t queue_depth;
    uint32_t telemetry_consumer_ready;
    IPCTelemetry telemetry;
} IPCResponse;

/* FNV-1a over the fixed-size, zero-initialised message excluding checksum. */
static inline uint32_t ipc_calculate_checksum(const IPCMessage *m)
{
    const unsigned char *p;
    size_t i, off, end;
    uint32_t h = 2166136261U;

    if (m == NULL) return 0U;
    p = (const unsigned char *)m;
    off = offsetof(IPCMessage, checksum);
    end = off + sizeof(m->checksum);

    for (i = 0; i < sizeof(*m); ++i) {
        if (i >= off && i < end) continue;
        h ^= (uint32_t)p[i];
        h *= 16777619U;
    }
    return h;
}

static inline void ipc_prepare_message(IPCMessage *m)
{
    if (m != NULL) {
        m->checksum = 0U;
        m->checksum = ipc_calculate_checksum(m);
    }
}

#endif
