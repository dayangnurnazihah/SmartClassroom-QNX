
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <errno.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include "ipc_protocol.h"

int main(void)
{
    int coid;
    IPCMessage m;
    IPCResponse r;
    sigset_t set;
    int sig;

    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);

    if (sigprocmask(SIG_BLOCK, &set, NULL) == -1) {
        perror("sigprocmask");
        return EXIT_FAILURE;
    }

    coid = name_open(IPC_SERVER_NAME, 0);

    if (coid == -1) {
        perror("name_open");
        return EXIT_FAILURE;
    }

    memset(&m, 0, sizeof(m));
    memset(&r, 0, sizeof(r));

    m.message_type = IPC_MSG_SUBSCRIBE_EVENTS;
    m.version = IPC_PROTOCOL_VERSION;
    m.sequence_number = 1;
    m.auth_token = IPC_AUTH_TOKEN;

    /* Create and register a secure notification event. */
    SIGEV_SIGNAL_INIT(&m.event, SIGUSR1);

    if (MsgRegisterEvent(&m.event, coid) == -1) {
        perror("MsgRegisterEvent");
        name_close(coid);
        return EXIT_FAILURE;
    }

    /* Calculate checksum after event registration. */
    ipc_prepare_message(&m);

    printf("[EVENT CLIENT] subscribing...\n");

    if (MsgSend(coid, &m, sizeof(m), &r, sizeof(r)) == -1) {
        perror("MsgSend subscribe");
        MsgUnregisterEvent(&m.event);
        name_close(coid);
        return EXIT_FAILURE;
    }

    if (r.status != IPC_STATUS_OK) {
        fprintf(stderr, "[EVENT CLIENT] subscription failed: %d\n",
                r.status);
        MsgUnregisterEvent(&m.event);
        name_close(coid);
        return EXIT_FAILURE;
    }

    printf("[EVENT CLIENT] subscribed; waiting for telemetry notification...\n");

    if (sigwait(&set, &sig) != 0) {
        fprintf(stderr, "[EVENT CLIENT] sigwait failed\n");
        MsgUnregisterEvent(&m.event);
        name_close(coid);
        return EXIT_FAILURE;
    }

    printf("[EVENT CLIENT] received SIGUSR1 notification\n");

    MsgUnregisterEvent(&m.event);
    name_close(coid);

    return EXIT_SUCCESS;
}
