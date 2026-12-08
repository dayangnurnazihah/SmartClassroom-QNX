#ifndef IPC_SECURITY_H
#define IPC_SECURITY_H

#include "ipc_protocol.h"

int ipc_verify_authentication(const IPCMessage *message);
int ipc_verify_checksum(const IPCMessage *message);
int ipc_validate_telemetry(const IPCTelemetry *telemetry);
int ipc_validate_health(const IPCHealthReport *health);
IPCStatus ipc_validate_message(const IPCMessage *message);

#endif
