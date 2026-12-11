#include "ipc_security.h"

int ipc_verify_authentication(const IPCMessage *m)
{
    return (m != NULL && m->auth_token == IPC_AUTH_TOKEN);
}

int ipc_verify_checksum(const IPCMessage *m)
{
    return (m != NULL && m->checksum == ipc_calculate_checksum(m));
}

int ipc_validate_telemetry(const IPCTelemetry *t)
{
    if (t == NULL) return 0;
    if (t->raw_temperature < 0 || t->raw_temperature > 60) return 0;
    if (t->raw_co2 < 250 || t->raw_co2 > 5000) return 0;
    if (t->temperature < 0 || t->temperature > 60) return 0;
    if (t->co2 < 250 || t->co2 > 5000) return 0;
    if (t->occupancy < 0 || t->occupancy > 40) return 0;
    if (t->anomaly > 1U) return 0;
    if (t->actuator.ventilation_on > 1U ||
        t->actuator.warning_active > 1U) return 0;
    return 1;
}

int ipc_validate_health(const IPCHealthReport *h)
{
    if (h == NULL)
        return 0;

    if (h->processed_readings > h->generated_readings)
        return 0;

    if (h->dropped_readings > h->generated_readings)
        return 0;

    if ((uint64_t)h->processed_readings +
        (uint64_t)h->dropped_readings >
        (uint64_t)h->generated_readings)
        return 0;

    return 1;
}

IPCStatus ipc_validate_message(const IPCMessage *m)
{
    if (m == NULL) return IPC_STATUS_INVALID_DATA;
    if (m->version != IPC_PROTOCOL_VERSION)
        return IPC_STATUS_INVALID_VERSION;
    if (!ipc_verify_authentication(m))
        return IPC_STATUS_AUTH_FAILED;
    if (!ipc_verify_checksum(m))
        return IPC_STATUS_CHECKSUM_FAILED;

    switch (m->message_type) {
    case IPC_MSG_TELEMETRY:
        return ipc_validate_telemetry(&m->payload.telemetry) ?
               IPC_STATUS_OK : IPC_STATUS_INVALID_DATA;
    case IPC_MSG_HEALTH_REPORT:
        return ipc_validate_health(&m->payload.health) ?
               IPC_STATUS_OK : IPC_STATUS_INVALID_DATA;
    case IPC_MSG_SUBSCRIBE_EVENTS:
    case IPC_MSG_GET_TELEMETRY:
    case IPC_MSG_SHUTDOWN:
    case IPC_MSG_TELEMETRY_READY:
    case IPC_MSG_DRAIN_COMPLETE:
    case IPC_MSG_GET_STATUS:
        return IPC_STATUS_OK;
    default:
        return IPC_STATUS_INVALID_TYPE;
    }
}
