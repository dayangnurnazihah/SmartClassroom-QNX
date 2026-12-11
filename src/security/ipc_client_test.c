
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <sys/neutrino.h>
#include <sys/dispatch.h>

#include "ipc_protocol.h"

static int send_request(
    int coid,
    IPCMessage *m,
    IPCResponse *r)
{
    memset(r, 0, sizeof(*r));

    if (MsgSend(
            coid,
            m,
            sizeof(*m),
            r,
            sizeof(*r)) == -1) {

        perror("[CLIENT] MsgSend");
        return -1;
    }

    printf("[CLIENT] status=%d sequence=%u\n",
           r->status,
           r->sequence_number);

    return r->status;
}

static void init_message(
    IPCMessage *m,
    uint16_t type,
    uint32_t seq)
{
    memset(m, 0, sizeof(*m));

    m->message_type = type;
    m->version = IPC_PROTOCOL_VERSION;
    m->sequence_number = seq;
    m->auth_token = IPC_AUTH_TOKEN;
}

static void fill_telemetry(IPCMessage *m, uint32_t id)
{
    m->payload.telemetry.reading_id = id;
    m->payload.telemetry.raw_temperature = 25;
    m->payload.telemetry.raw_co2 = 800;
    m->payload.telemetry.temperature = 25;
    m->payload.telemetry.co2 = 800;
    m->payload.telemetry.occupancy = 10;
}

int main(void)
{
    int coid;
    uint32_t seq = 1;
    IPCMessage m;
    IPCResponse r;
    int failures = 0;
    int status;

    coid = name_open(IPC_SERVER_NAME, 0);

    if (coid == -1) {
        perror("[CLIENT] name_open");
        return EXIT_FAILURE;
    }

    /* TEST 1: Valid telemetry */
    init_message(&m, IPC_MSG_TELEMETRY, seq++);
    fill_telemetry(&m, 1);

    ipc_prepare_message(&m);

    status = send_request(coid, &m, &r);

    if (status != IPC_STATUS_OK)
        failures++;

    /* TEST 2: Valid health report */
    init_message(&m, IPC_MSG_HEALTH_REPORT, seq++);

    m.payload.health.generated_readings = 40;
    m.payload.health.processed_readings = 40;
    m.payload.health.dropped_readings = 0;
    m.payload.health.deadline_misses = 0;
    m.payload.health.max_execution_ns = 207000;
    m.payload.health.max_response_ns = 14930000;

    ipc_prepare_message(&m);

    status = send_request(coid, &m, &r);

    if (status != IPC_STATUS_OK)
        failures++;

    /* TEST 3: Retrieve telemetry */
    init_message(&m, IPC_MSG_GET_TELEMETRY, seq++);

    ipc_prepare_message(&m);

    status = send_request(coid, &m, &r);

    if (status == IPC_STATUS_OK && r.has_telemetry) {

        printf("[CLIENT] retrieved telemetry #%u "
               "temp=%d CO2=%d\n",
               r.telemetry.reading_id,
               r.telemetry.temperature,
               r.telemetry.co2);

    } else {

        printf("[CLIENT] telemetry retrieval returned "
               "status=%d\n", status);
        failures++;
    }

    /* TEST 4: Invalid authentication */
    init_message(&m, IPC_MSG_TELEMETRY, seq++);
    fill_telemetry(&m, 2);

    m.auth_token = 0U;

    ipc_prepare_message(&m);

    status = send_request(coid, &m, &r);

    if (status != IPC_STATUS_AUTH_FAILED) {
        printf("[CLIENT] expected authentication rejection\n");
        failures++;
    } else {
        printf("[CLIENT] authentication rejection PASSED\n");
    }

    /* TEST 5: Invalid checksum */
    init_message(&m, IPC_MSG_TELEMETRY, seq++);
    fill_telemetry(&m, 3);

    ipc_prepare_message(&m);

    /* Deliberately corrupt checksum AFTER calculation. */
    m.checksum ^= 0x1U;

    status = send_request(coid, &m, &r);

    if (status != IPC_STATUS_CHECKSUM_FAILED) {
        printf("[CLIENT] expected checksum rejection\n");
        failures++;
    } else {
        printf("[CLIENT] checksum rejection PASSED\n");
    }

    name_close(coid);

    printf("\n[CLIENT] %s\n",
           failures ? "TESTS FAILED" : "BASIC TESTS PASSED");

    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
