#include "telemetry_client.h"
#include "host_bridge.h"
#include "stress_fault.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "ipc_protocol.h"
#include "ipc_security.h"

#define RETRY_INITIAL_MS 500U
#define RETRY_MAX_MS 5000U
#define STRESS_DEFAULT_PRIORITY 5
#define CSV_PATH "/tmp/smartclassroom_telemetry.csv"

static atomic_bool g_running = ATOMIC_VAR_INIT(true);

static void stop_handler(int signal_number)
{
    (void)signal_number;
    atomic_store(&g_running, false);
}

static void sleep_ms(unsigned milliseconds)
{
    struct timespec delay;
    delay.tv_sec = (time_t)(milliseconds / 1000U);
    delay.tv_nsec = (long)(milliseconds % 1000U) * 1000000L;
    while (atomic_load(&g_running) && nanosleep(&delay, &delay) == -1 &&
           errno == EINTR) {
    }
}

static double elapsed_ms(struct timespec start, struct timespec end)
{
    return (double)(end.tv_sec - start.tv_sec) * 1000.0 +
           (double)(end.tv_nsec - start.tv_nsec) / 1000000.0;
}

static const char *status_name(int status)
{
    static const char *const names[] = {
        "OK", "INVALID_TYPE", "INVALID_VERSION", "INVALID_DATA",
        "AUTH_FAILED", "CHECKSUM_FAILED", "SEQUENCE_ERROR",
        "QUEUE_FULL", "NO_DATA", "INTERNAL_ERROR", "SHUTTING_DOWN"
    };
    if (status < IPC_STATUS_OK || status > IPC_STATUS_SHUTTING_DOWN)
        return "UNKNOWN";
    return names[status];
}

static void usage(const char *program)
{
    printf(
        "Usage: %s [options]\n"
        "  --host <IPv4>           Dashboard host (default %s)\n"
        "  --port <1-65535>        Dashboard UDP port (default %u)\n"
        "  --mock                  Generate offline telemetry\n"
        "  --stress-threads <N>    Start N controlled CPU-load workers\n"
        "  --stress-priority <N>   Requested SCHED_RR worker priority\n"
        "  --inject-bad-auth       Verify authentication rejection\n"
        "  --inject-bad-checksum   Verify checksum rejection\n"
        "  --inject-malformed      Send a truncated IPC packet\n"
        "  --inject-disconnect     Close and reconnect mid-stream\n"
        "  --help                  Show this help\n",
        program, TELEMETRY_DEFAULT_HOST, TELEMETRY_DEFAULT_PORT);
}

static int parse_unsigned(const char *text, unsigned long maximum,
                          unsigned long *value)
{
    char *end = NULL;
    unsigned long parsed;
    errno = 0;
    parsed = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || parsed > maximum)
        return -1;
    *value = parsed;
    return 0;
}

static int parse_options(int argc, char **argv, TelemetryOptions *options)
{
    int index;
    memset(options, 0, sizeof(*options));
    options->host = TELEMETRY_DEFAULT_HOST;
    options->port = (uint16_t)TELEMETRY_DEFAULT_PORT;
    options->stress_priority = STRESS_DEFAULT_PRIORITY;

    for (index = 1; index < argc; ++index) {
        unsigned long value;
        if (strcmp(argv[index], "--host") == 0 && index + 1 < argc) {
            options->host = argv[++index];
        } else if (strcmp(argv[index], "--port") == 0 && index + 1 < argc) {
            if (parse_unsigned(argv[++index], 65535UL, &value) == -1 || value == 0UL)
                return -1;
            options->port = (uint16_t)value;
        } else if (strcmp(argv[index], "--stress-threads") == 0 && index + 1 < argc) {
            if (parse_unsigned(argv[++index], 256UL, &value) == -1)
                return -1;
            options->stress_threads = (unsigned)value;
        } else if (strcmp(argv[index], "--stress-priority") == 0 && index + 1 < argc) {
            if (parse_unsigned(argv[++index], 255UL, &value) == -1)
                return -1;
            options->stress_priority = (int)value;
        } else if (strcmp(argv[index], "--mock") == 0) {
            options->mock = 1;
        } else if (strcmp(argv[index], "--inject-bad-auth") == 0) {
            options->inject_bad_auth = 1;
        } else if (strcmp(argv[index], "--inject-bad-checksum") == 0) {
            options->inject_bad_checksum = 1;
        } else if (strcmp(argv[index], "--inject-malformed") == 0) {
            options->inject_malformed = 1;
        } else if (strcmp(argv[index], "--inject-disconnect") == 0) {
            options->inject_disconnect = 1;
        } else if (strcmp(argv[index], "--help") == 0) {
            usage(argv[0]);
            return 1;
        } else {
            fprintf(stderr, "Unknown or incomplete option: %s\n", argv[index]);
            return -1;
        }
    }
    return 0;
}

static void initialize_request(IPCMessage *request, uint32_t sequence)
{
    memset(request, 0, sizeof(*request));
    request->message_type = IPC_MSG_GET_TELEMETRY;
    request->version = IPC_PROTOCOL_VERSION;
    request->sequence_number = sequence;
    request->auth_token = IPC_AUTH_TOKEN;
    ipc_prepare_message(request);
}

static int send_control_message(int coid, uint16_t message_type,
                                uint32_t sequence)
{
    IPCMessage request;
    IPCResponse response;

    memset(&request, 0, sizeof(request));
    memset(&response, 0, sizeof(response));
    request.message_type = message_type;
    request.version = IPC_PROTOCOL_VERSION;
    request.sequence_number = sequence;
    request.auth_token = IPC_AUTH_TOKEN;
    ipc_prepare_message(&request);

    if (MsgSend(coid, &request, sizeof(request),
                &response, sizeof(response)) == -1) {
        perror("[TELEMETRY] control MsgSend");
        return -1;
    }
    if (response.message_type != message_type ||
        response.version != IPC_PROTOCOL_VERSION ||
        response.sequence_number != sequence ||
        response.status != IPC_STATUS_OK) {
        fprintf(stderr, "[TELEMETRY] control message %u rejected: %d\n",
                (unsigned)message_type, response.status);
        return -1;
    }
    return 0;
}

static int connect_to_broker(void)
{
    unsigned delay_ms = RETRY_INITIAL_MS;
    while (atomic_load(&g_running)) {
        int coid = name_open(IPC_SERVER_NAME, 0);
        if (coid != -1) {
            printf("[TELEMETRY] connected to %s\n", IPC_SERVER_NAME);
            return coid;
        }
        fprintf(stderr, "[TELEMETRY] broker unavailable (%s); retry in %u ms\n",
                strerror(errno), delay_ms);
        sleep_ms(delay_ms);
        if (delay_ms < RETRY_MAX_MS) {
            delay_ms *= 2U;
            if (delay_ms > RETRY_MAX_MS) delay_ms = RETRY_MAX_MS;
        }
    }
    return -1;
}

static int publish_dashboard(HostBridge *bridge, TelemetryAggregate *aggregate)
{
    char json[HOST_BRIDGE_JSON_CAPACITY];
    if (host_bridge_format_json(aggregate, json, sizeof(json)) == -1) {
        fprintf(stderr, "[UDP] could not format dashboard JSON\n");
        host_bridge_record_transport_error(aggregate);
        return -1;
    }
    if (host_bridge_send(bridge, json) == -1) {
        fprintf(stderr, "[UDP] sendto failed: %s\n", strerror(errno));
        host_bridge_record_transport_error(aggregate);
        return -1;
    }
    return 0;
}

static int validate_response(const IPCMessage *request,
                             const IPCResponse *response)
{
    if (response->message_type != IPC_MSG_GET_TELEMETRY ||
        response->version != IPC_PROTOCOL_VERSION ||
        response->sequence_number != request->sequence_number ||
        response->status < IPC_STATUS_OK ||
        response->status > IPC_STATUS_SHUTTING_DOWN ||
        response->has_telemetry > 1U)
        return -1;
    if (response->status == IPC_STATUS_OK) {
        if (response->has_telemetry == 0U ||
            !ipc_validate_telemetry(&response->telemetry))
            return -1;
    } else if (response->has_telemetry != 0U) {
        return -1;
    }
    return 0;
}

static void record_csv(TestCsvLog *csv, const TelemetryAggregate *aggregate)
{
    struct timespec now;
    struct tm parts;
    char timestamp[40];
    if (clock_gettime(CLOCK_REALTIME, &now) == 0 &&
        localtime_r(&now.tv_sec, &parts) != NULL &&
        strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S%z",
                 &parts) > 0U) {
        printf("[METRICS %s] mode=%s latency=%.3f ms sent=%llu received=%llu rejections=%llu errors=%llu\n",
               timestamp, aggregate->last_mode, aggregate->last_latency_ms,
               (unsigned long long)aggregate->packets_sent,
               (unsigned long long)aggregate->packets_received,
               (unsigned long long)aggregate->broker_rejections,
               (unsigned long long)aggregate->transport_errors);
    }
    test_csv_record(csv, aggregate->last_mode, aggregate->last_latency_ms,
                    aggregate->packets_sent, aggregate->packets_received,
                    aggregate->broker_rejections, aggregate->transport_errors);
}

static void run_fault_mode(int coid, FaultMode mode, uint32_t sequence,
                           int expected_status, TelemetryAggregate *aggregate,
                           TestCsvLog *csv, HostBridge *bridge)
{
    FaultResult result;
    int rc = fault_inject(coid, mode, sequence, &result);
    if (rc != 0) {
        fprintf(stderr, "[FAULT] injection failed: %s\n", strerror(rc));
        aggregate->packets_sent += result.packets_sent;
        aggregate->packets_received += result.packets_received;
        if (result.mode != NULL)
            (void)snprintf(aggregate->last_mode, sizeof(aggregate->last_mode),
                           "%s", result.mode);
        host_bridge_record_transport_error(aggregate);
        record_csv(csv, aggregate);
        return;
    }
    host_bridge_record_exchange(aggregate, result.mode, result.latency_ms,
                                result.broker_status,
                                result.packets_sent != 0U,
                                result.packets_received != 0U, 1);
    printf("[FAULT] %s status=%s(%d) latency=%.3f ms: %s\n",
           result.mode, status_name(result.broker_status), result.broker_status,
           result.latency_ms,
           result.broker_status == expected_status ? "PASSED" : "FAILED");
    if (result.broker_status != expected_status)
        host_bridge_record_transport_error(aggregate);
    record_csv(csv, aggregate);
    (void)publish_dashboard(bridge, aggregate);
}

static void run_mock(HostBridge *bridge, TelemetryAggregate *aggregate,
                     TestCsvLog *csv)
{
    uint32_t reading_id = 1U;
    printf("[TELEMETRY] mock mode active\n");
    while (atomic_load(&g_running)) {
        IPCTelemetry sample;
        memset(&sample, 0, sizeof(sample));
        sample.reading_id = reading_id;
        sample.raw_temperature = 23 + (int32_t)(reading_id % 10U);
        sample.temperature = sample.raw_temperature;
        sample.raw_co2 = 650 + (int32_t)((reading_id * 73U) % 1000U);
        sample.co2 = sample.raw_co2;
        sample.occupancy = 8 + (int32_t)(reading_id % 25U);
        sample.anomaly = (uint8_t)((reading_id % 15U) == 0U);
        sample.actuator.ventilation_on =
            (uint8_t)(sample.temperature >= 30 || sample.co2 >= 1000);
        sample.actuator.warning_active =
            (uint8_t)(sample.co2 >= 1400 || sample.anomaly != 0U);
        host_bridge_record_telemetry(aggregate, &sample);
        host_bridge_record_exchange(aggregate, "mock", 0.0,
                                    IPC_STATUS_OK, 0, 0, 0);
        printf("[MOCK] #%u temp=%d C CO2=%d ppm occupancy=%d\n",
               sample.reading_id, sample.temperature, sample.co2,
               sample.occupancy);
        record_csv(csv, aggregate);
        (void)publish_dashboard(bridge, aggregate);
        ++reading_id;
        sleep_ms(1000U);
    }
}

int main(int argc, char **argv)
{
    TelemetryOptions options;
    TelemetryAggregate aggregate;
    HostBridge bridge;
    StressLoad stress;
    TestCsvLog csv;
    struct sigaction action;
    uint32_t sequence = 1U;
    int coid = -1;
    int fault_tests_done = 0;
    int disconnect_done = 0;
    int ready_announced = 0;
    int parse_result;
    int exit_code = EXIT_SUCCESS;

    parse_result = parse_options(argc, argv, &options);
    if (parse_result != 0) {
        if (parse_result < 0) usage(argv[0]);
        return parse_result < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
    }

    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) == -1 ||
        sigaction(SIGTERM, &action, NULL) == -1) {
        perror("sigaction");
        return EXIT_FAILURE;
    }

    host_bridge_aggregate_init(&aggregate);
    memset(&bridge, 0, sizeof(bridge));
    bridge.socket_fd = -1;
    memset(&stress, 0, sizeof(stress));
    memset(&csv, 0, sizeof(csv));

    if (host_bridge_open(&bridge, options.host, options.port) == -1) {
        fprintf(stderr, "[UDP] cannot open bridge to %s:%u: %s\n",
                options.host, options.port, strerror(errno));
        return EXIT_FAILURE;
    }
    printf("[UDP] streaming dashboard JSON to %s:%u\n",
           options.host, options.port);

    {
        int rc = test_csv_open(&csv, CSV_PATH);
        if (rc != 0) {
            fprintf(stderr, "[CSV] cannot open %s: %s\n", CSV_PATH, strerror(rc));
            host_bridge_close(&bridge);
            return EXIT_FAILURE;
        }
    }

    if (options.stress_threads > 0U) {
        int rc = stress_load_start(&stress, options.stress_threads,
                                   options.stress_priority);
        if (rc != 0) {
            fprintf(stderr, "[STRESS] start failed: %s\n", strerror(rc));
            exit_code = EXIT_FAILURE;
            goto cleanup;
        }
    }

    if (options.mock) {
        if (options.inject_bad_auth || options.inject_bad_checksum ||
            options.inject_malformed || options.inject_disconnect)
            fprintf(stderr, "[FAULT] broker injections are unavailable in mock mode\n");
        run_mock(&bridge, &aggregate, &csv);
        goto cleanup;
    }

    while (atomic_load(&g_running)) {
        IPCMessage request;
        IPCResponse response;
        struct timespec start, end;
        double latency;

        if (coid < 0) {
            coid = connect_to_broker();
            if (coid < 0) break;
            ready_announced = 0;
        }
        if (!ready_announced) {
            if (send_control_message(coid, IPC_MSG_TELEMETRY_READY, sequence++) == -1) {
                (void)name_close(coid);
                coid = -1;
                sleep_ms(RETRY_INITIAL_MS);
                continue;
            }
            ready_announced = 1;
        }

        if (!fault_tests_done) {
            if (options.inject_bad_auth)
                run_fault_mode(coid, FAULT_BAD_AUTH, sequence++,
                               IPC_STATUS_AUTH_FAILED, &aggregate, &csv, &bridge);
            if (options.inject_bad_checksum)
                run_fault_mode(coid, FAULT_BAD_CHECKSUM, sequence++,
                               IPC_STATUS_CHECKSUM_FAILED, &aggregate, &csv, &bridge);
            if (options.inject_malformed)
                run_fault_mode(coid, FAULT_MALFORMED, sequence++,
                               IPC_STATUS_INVALID_DATA, &aggregate, &csv, &bridge);
            fault_tests_done = 1;
        }

        initialize_request(&request, sequence++);
        memset(&response, 0, sizeof(response));
        if (clock_gettime(CLOCK_MONOTONIC, &start) == -1) {
            perror("clock_gettime");
            exit_code = EXIT_FAILURE;
            break;
        }
        if (MsgSend(coid, &request, sizeof(request),
                    &response, sizeof(response)) == -1) {
            int saved_errno = errno;
            fprintf(stderr, "[TELEMETRY] connection lost: %s\n",
                    strerror(saved_errno));
            ++aggregate.packets_sent;
            (void)snprintf(aggregate.last_mode, sizeof(aggregate.last_mode),
                           "connection-drop");
            host_bridge_record_transport_error(&aggregate);
            record_csv(&csv, &aggregate);
            (void)publish_dashboard(&bridge, &aggregate);
            (void)name_close(coid);
            coid = -1;
            sleep_ms(RETRY_INITIAL_MS);
            continue;
        }
        if (clock_gettime(CLOCK_MONOTONIC, &end) == -1) {
            perror("clock_gettime");
            exit_code = EXIT_FAILURE;
            break;
        }
        latency = elapsed_ms(start, end);

        if (validate_response(&request, &response) == -1) {
            fprintf(stderr, "[TELEMETRY] malformed broker response\n");
            host_bridge_record_transport_error(&aggregate);
            record_csv(&csv, &aggregate);
            (void)name_close(coid);
            coid = -1;
            continue;
        }

        if (response.status == IPC_STATUS_SHUTTING_DOWN) {
            host_bridge_record_exchange(&aggregate, "shutdown-drain", latency,
                                        response.status, 1, 1, 0);
            record_csv(&csv, &aggregate);
            (void)publish_dashboard(&bridge, &aggregate);
            printf("[TELEMETRY] broker is shutting down and queue is empty\n");
            if (send_control_message(coid, IPC_MSG_DRAIN_COMPLETE, sequence++) == -1)
                exit_code = EXIT_FAILURE;
            else
                printf("[TELEMETRY] queue drain acknowledged\n");
            goto cleanup;
        }

        host_bridge_record_exchange(&aggregate, "get-telemetry", latency,
                                    response.status, 1, 1, 0);

        if (response.status == IPC_STATUS_OK) {
            host_bridge_record_telemetry(&aggregate, &response.telemetry);

            printf("[TELEMETRY] #%u temp=%d C CO2=%d ppm occupancy=%d latency=%.3f ms\n",
                   response.telemetry.reading_id,
                   response.telemetry.temperature,
                   response.telemetry.co2,
                   response.telemetry.occupancy, latency);

            record_csv(&csv, &aggregate);
            (void)publish_dashboard(&bridge, &aggregate);

        } else if (response.status != IPC_STATUS_NO_DATA) {
            fprintf(stderr, "[TELEMETRY] broker status=%s(%d)\n",
                    status_name(response.status), response.status);

            record_csv(&csv, &aggregate);
            (void)publish_dashboard(&bridge, &aggregate);
        }
        if (options.inject_disconnect && !disconnect_done) {
            printf("[FAULT] inject-disconnect: closing channel mid-stream\n");
            (void)snprintf(aggregate.last_mode, sizeof(aggregate.last_mode),
                           "inject-disconnect");
            ++aggregate.injected_faults;
            record_csv(&csv, &aggregate);
            (void)publish_dashboard(&bridge, &aggregate);
            (void)name_close(coid);
            coid = -1;
            disconnect_done = 1;
            sleep_ms(RETRY_INITIAL_MS);
            continue;
        }
        sleep_ms(TELEMETRY_POLL_MS);
    }

cleanup:
    if (coid >= 0) (void)name_close(coid);
    stress_load_stop(&stress);
    test_csv_close(&csv);
    host_bridge_close(&bridge);
    printf("[TELEMETRY] shutdown: samples=%llu sent=%llu received=%llu rejections=%llu errors=%llu\n",
           (unsigned long long)aggregate.sample_count,
           (unsigned long long)aggregate.packets_sent,
           (unsigned long long)aggregate.packets_received,
           (unsigned long long)aggregate.broker_rejections,
           (unsigned long long)aggregate.transport_errors);
    return exit_code;
}
