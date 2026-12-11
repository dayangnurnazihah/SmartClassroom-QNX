
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>

#include <sys/neutrino.h>
#include <sys/dispatch.h>

#include "ipc_protocol.h"
#include "ipc_security.h"

#define IPC_EVENT_SIGNAL SIGUSR1

typedef struct {
    int used;
    int scoid;
    uint32_t last_sequence;
} ClientState;

typedef struct {
    int used;
    int rcvid;
    int scoid;
    struct sigevent event;
} Subscriber;

typedef struct {
    IPCTelemetry items[IPC_QUEUE_CAPACITY];
    unsigned head;
    unsigned count;
} TelemetryQueue;

static volatile sig_atomic_t g_running = 1;
static int g_shutdown_requested;
static int g_consumer_ready;
static int g_consumer_scoid = -1;
static int g_consumer_drained;
static unsigned long g_telemetry_enqueued;
static unsigned long g_telemetry_dequeued;
static ClientState g_clients[IPC_MAX_CLIENTS];
static Subscriber g_subscribers[IPC_MAX_CLIENTS];
static TelemetryQueue g_queue;

static unsigned long g_received;
static unsigned long g_accepted;
static unsigned long g_rejected;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static ClientState *client_for(int scoid)
{
    unsigned i;
    ClientState *free_slot = NULL;

    for (i = 0; i < IPC_MAX_CLIENTS; ++i) {
        if (g_clients[i].used &&
            g_clients[i].scoid == scoid)
            return &g_clients[i];

        if (!g_clients[i].used && free_slot == NULL)
            free_slot = &g_clients[i];
    }

    if (free_slot != NULL) {
        free_slot->used = 1;
        free_slot->scoid = scoid;
        free_slot->last_sequence = 0U;
    }

    return free_slot;
}

static void remove_client(int scoid)
{
    unsigned i;

    for (i = 0; i < IPC_MAX_CLIENTS; ++i) {

        if (g_clients[i].used &&
            g_clients[i].scoid == scoid) {
            memset(&g_clients[i], 0,
                   sizeof(g_clients[i]));
        }

        if (g_subscribers[i].used &&
            g_subscribers[i].scoid == scoid) {

            memset(&g_subscribers[i], 0,
                   sizeof(g_subscribers[i]));
        }
    }
}

static int queue_push(const IPCTelemetry *t)
{
    unsigned tail;

    if (g_queue.count >= IPC_QUEUE_CAPACITY)
        return -1;

    tail = (g_queue.head + g_queue.count)
           % IPC_QUEUE_CAPACITY;

    g_queue.items[tail] = *t;
    ++g_queue.count;

    return 0;
}

static int queue_pop(IPCTelemetry *t)
{
    if (g_queue.count == 0U)
        return -1;

    *t = g_queue.items[g_queue.head];

    g_queue.head =
        (g_queue.head + 1U) % IPC_QUEUE_CAPACITY;

    --g_queue.count;

    return 0;
}

static void reply_status(
    int rcvid,
    const IPCMessage *m,
    IPCStatus status,
    const IPCTelemetry *t)
{
    IPCResponse response;

    memset(&response, 0, sizeof(response));

    response.message_type = (m != NULL) ? m->message_type : IPC_MSG_GET_TELEMETRY;
    response.version = IPC_PROTOCOL_VERSION;

    response.sequence_number =
        (m != NULL) ? m->sequence_number : 0U;

    response.status = (int32_t)status;
    response.queue_depth = g_queue.count;
    response.telemetry_consumer_ready = (uint32_t)(g_consumer_ready != 0);

    if (t != NULL) {
        response.has_telemetry = 1U;
        response.telemetry = *t;
    }

    if (MsgReply(
            rcvid, EOK,
            &response, sizeof(response)) == -1) {
        perror("[BROKER] MsgReply");
    }
}

static void print_telemetry(const IPCTelemetry *t)
{
    printf(
        "[BROKER] accepted telemetry #%u: "
        "temp=%d C CO2=%d ppm "
        "occupancy=%d fan=%u warning=%u\n",
        t->reading_id,
        t->temperature,
        t->co2,
        t->occupancy,
        (unsigned)t->actuator.ventilation_on,
        (unsigned)t->actuator.warning_active
    );
}

/*
 * Notify all registered subscribers.
 * Each subscription is one-shot.
 */
static void notify_subscribers(void)
{
    unsigned i;

    for (i = 0; i < IPC_MAX_CLIENTS; ++i) {

        if (g_subscribers[i].used) {

            int rcvid = g_subscribers[i].rcvid;
            struct sigevent event = g_subscribers[i].event;

            if (MsgDeliverEvent(rcvid, &event) == -1) {
                perror("[BROKER] MsgDeliverEvent");
            } else {
                printf(
                    "[BROKER] event delivered (scoid=%d)\n",
                    g_subscribers[i].scoid
                );
            }

            memset(&g_subscribers[i], 0,
                   sizeof(g_subscribers[i]));
        }
    }
}

/*
 * Register a subscriber.
 * One outstanding subscription per client.
 */
static int add_subscriber(
    int rcvid,
    int scoid,
    const struct sigevent *event)
{
    unsigned i;

    if (event == NULL)
        return -1;

    for (i = 0; i < IPC_MAX_CLIENTS; ++i) {

        if (g_subscribers[i].used &&
            g_subscribers[i].scoid == scoid) {
            return -1;
        }

        if (!g_subscribers[i].used) {

            g_subscribers[i].used = 1;
            g_subscribers[i].rcvid = rcvid;
            g_subscribers[i].scoid = scoid;
            g_subscribers[i].event = *event;

            return 0;
        }
    }

    return -1;
}

int main(void)
{
    name_attach_t *attach;

    union {
        struct _pulse pulse;
        IPCMessage message;
    } incoming;

    struct _msg_info info;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    memset(g_clients, 0, sizeof(g_clients));
    memset(g_subscribers, 0, sizeof(g_subscribers));
    memset(&g_queue, 0, sizeof(g_queue));

    printf("Smart Classroom IPC Security Broker\n");

    attach = name_attach(
        NULL, IPC_SERVER_NAME, 0);

    if (attach == NULL) {
        perror("[BROKER] name_attach");
        return EXIT_FAILURE;
    }

    printf(
        "[BROKER] registered as %s (chid=%d)\n",
        IPC_SERVER_NAME,
        attach->chid
    );

    while (g_running) {

        int rcvid;
        IPCMessage *message;
        IPCStatus status;
        ClientState *client;

        memset(&incoming, 0, sizeof(incoming));
        memset(&info, 0, sizeof(info));

        rcvid = MsgReceive(
            attach->chid,
            &incoming,
            sizeof(incoming),
            &info
        );

        if (rcvid == -1) {

            if (errno == EINTR && !g_running)
                break;

            if (errno == EINTR)
                continue;

            perror("[BROKER] MsgReceive");
            continue;
        }

        /* Handle QNX pulses. */
        if (rcvid == 0) {

            if (incoming.pulse.code ==
                _PULSE_CODE_DISCONNECT) {

                remove_client(incoming.pulse.scoid);
                if (incoming.pulse.scoid == g_consumer_scoid) {
                    g_consumer_ready = 0;
                    g_consumer_scoid = -1;
                }

                (void)ConnectDetach(
                    incoming.pulse.scoid);

                printf(
                    "[BROKER] client disconnected "
                    "(scoid=%d)\n",
                    incoming.pulse.scoid
                );

            } else if (
                incoming.pulse.code ==
                _PULSE_CODE_UNBLOCK) {

                int abandoned_rcvid =
                    incoming.pulse.value.sival_int;

                unsigned i;

                for (i = 0; i < IPC_MAX_CLIENTS; ++i) {

                    if (g_subscribers[i].used &&
                        g_subscribers[i].rcvid ==
                        abandoned_rcvid) {

                        memset(
                            &g_subscribers[i], 0,
                            sizeof(g_subscribers[i]));

                        break;
                    }
                }
            }

            continue;
        }

        ++g_received;

        /* Check message size. */
        if (info.msglen != (long)sizeof(IPCMessage)) {

            ++g_rejected;

            reply_status(
                rcvid, NULL,
                IPC_STATUS_INVALID_DATA, NULL);

            continue;
        }

        message = &incoming.message;

        /* Validate authentication, checksum and data. */
        status = ipc_validate_message(message);

        if (status != IPC_STATUS_OK) {

            ++g_rejected;

            reply_status(
                rcvid, message, status, NULL);

            continue;
        }

        /* Identify the connected client. */
        client = client_for(info.scoid);

        if (client == NULL) {

            ++g_rejected;

            reply_status(
                rcvid, message,
                IPC_STATUS_INTERNAL_ERROR, NULL);

            continue;
        }

        /* Reject duplicate or old sequence numbers. */
        if (message->sequence_number == 0U ||
            message->sequence_number <=
            client->last_sequence) {

            ++g_rejected;

            reply_status(
                rcvid, message,
                IPC_STATUS_SEQUENCE_ERROR, NULL);

            continue;
        }

        client->last_sequence =
            message->sequence_number;

        switch (message->message_type) {

        case IPC_MSG_TELEMETRY:
            if (g_shutdown_requested) {
                ++g_rejected;
                reply_status(rcvid, message, IPC_STATUS_INTERNAL_ERROR, NULL);
                break;
            }

            if (queue_push(
                    &message->payload.telemetry) == -1) {

                ++g_rejected;

                reply_status(
                    rcvid, message,
                    IPC_STATUS_QUEUE_FULL, NULL);

                break;
            }

            ++g_accepted;
            ++g_telemetry_enqueued;

            print_telemetry(
                &message->payload.telemetry);

            reply_status(
                rcvid, message,
                IPC_STATUS_OK, NULL);

            notify_subscribers();

            break;

        case IPC_MSG_HEALTH_REPORT:

            ++g_accepted;

            printf(
                "[BROKER] health: generated=%u "
                "processed=%u dropped=%u "
                "deadline_misses=%u\n",
                message->payload.health.generated_readings,
                message->payload.health.processed_readings,
                message->payload.health.dropped_readings,
                message->payload.health.deadline_misses
            );

            reply_status(
                rcvid, message,
                IPC_STATUS_OK, NULL);

            break;

        case IPC_MSG_GET_TELEMETRY: {
            IPCTelemetry telemetry;

            if (queue_pop(&telemetry) == -1) {
                reply_status(
                    rcvid, message,
                    g_shutdown_requested ? IPC_STATUS_SHUTTING_DOWN :
                                           IPC_STATUS_NO_DATA,
                    NULL);
            } else {
                ++g_telemetry_dequeued;
                reply_status(
                    rcvid, message,
                    IPC_STATUS_OK, &telemetry);
            }
            break;
        }

        case IPC_MSG_SUBSCRIBE_EVENTS:

            if (add_subscriber(
                    rcvid,
                    info.scoid,
                    &message->event) == -1) {

                ++g_rejected;

                reply_status(
                    rcvid,
                    message,
                    IPC_STATUS_INTERNAL_ERROR,
                    NULL);

            } else {

                printf(
                    "[BROKER] client subscribed (scoid=%d)\n",
                    info.scoid
                );

                /* Reply immediately; retain rcvid for event delivery. */
                reply_status(
                    rcvid,
                    message,
                    IPC_STATUS_OK,
                    NULL);

                /* Notify immediately if telemetry is already queued. */
                if (g_queue.count > 0U) {
                    notify_subscribers();
                }
            }

            break;

        case IPC_MSG_TELEMETRY_READY:
            g_consumer_ready = 1;
            g_consumer_scoid = info.scoid;
            printf("[BROKER] telemetry consumer ready (scoid=%d)\n", info.scoid);
            reply_status(rcvid, message, IPC_STATUS_OK, NULL);
            break;

        case IPC_MSG_GET_STATUS:
            reply_status(rcvid, message, IPC_STATUS_OK, NULL);
            break;

        case IPC_MSG_SHUTDOWN:
            ++g_accepted;
            g_shutdown_requested = 1;
            printf("[BROKER] shutdown requested; draining %u queued telemetry item(s)\n",
                   g_queue.count);
            reply_status(rcvid, message, IPC_STATUS_OK, NULL);
            break;

        case IPC_MSG_DRAIN_COMPLETE:
            if (g_shutdown_requested && g_consumer_ready &&
                info.scoid == g_consumer_scoid && g_queue.count == 0U) {
                g_consumer_drained = 1;
                printf("[BROKER] telemetry consumer confirmed queue drain\n");
                reply_status(rcvid, message, IPC_STATUS_OK, NULL);
            } else {
                reply_status(rcvid, message, IPC_STATUS_INTERNAL_ERROR, NULL);
            }
            break;

        default:
            ++g_rejected;
            reply_status(
                rcvid, message,
                IPC_STATUS_INVALID_TYPE, NULL);
            break;
        }

        /* The broker exits only after the consumer has explicitly confirmed
         * that every queued telemetry item has been retrieved. */
        if (g_shutdown_requested && g_consumer_drained &&
            g_queue.count == 0U) {
            g_running = 0;
        }
    }

    /* Release outstanding subscriptions on shutdown. */
    {
        unsigned i;

        for (i = 0; i < IPC_MAX_CLIENTS; ++i) {

            if (g_subscribers[i].used) {

                (void)MsgError(
                    g_subscribers[i].rcvid,
                    ESHUTDOWN);

                memset(
                    &g_subscribers[i], 0,
                    sizeof(g_subscribers[i]));
            }
        }
    }

    printf(
        "\n[BROKER] received=%lu accepted=%lu rejected=%lu "
        "telemetry_enqueued=%lu telemetry_dequeued=%lu queued=%u\n",
        g_received, g_accepted, g_rejected,
        g_telemetry_enqueued, g_telemetry_dequeued, g_queue.count
    );

    name_detach(attach, 0);

    return EXIT_SUCCESS;
}
