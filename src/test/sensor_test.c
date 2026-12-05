/* =====================================================================
 * TEST ONLY -- MEMBER 1 STANDALONE DEMONSTRATION
 * REMOVE/EXCLUDE THIS ENTIRE FILE FROM THE INTEGRATED APPLICATION BUILD.
 * Keep it in Git as a regression test. Member 2 supplies the real actuator,
 * watchdog and integration main(). Do not compile both main() functions.
 * ===================================================================== */
#include "sensor_node.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/netmgr.h>

#define TEST_STOP (_PULSE_CODE_MINAVAIL + 11)
#define TEST_RELEASES 25

typedef struct { int chid; unsigned anomaly, invalid; int failed; } TestReceiver;

/* TEST ONLY: prints received notifications; NOT a watchdog. */
static void *test_receiver(void *arg) {
    TestReceiver *r = arg;
    for (;;) {
        struct _pulse pulse;
        if (MsgReceivePulse(r->chid, &pulse, sizeof(pulse), NULL) == -1) {
            if (errno == EINTR) continue;
            perror("test MsgReceivePulse");
            r->failed = 1;
            return NULL;
        }
        if (pulse.code == TEST_STOP) return NULL;
        if (pulse.code == SENSOR_PULSE_ANOMALY) {
            r->anomaly++;
            printf("[TEST PULSE] Abnormal CO2: %d ppm\n", pulse.value.sival_int);
        } else if (pulse.code == SENSOR_PULSE_INVALID) {
            r->invalid++;
            printf("[TEST PULSE] Invalid reading #%d\n", pulse.value.sival_int);
        }
    }
}

/* TEST ONLY: main acts as a mock consumer. Member 2's actuator thread
 * will call sensor_pop() instead. No actuator decisions are made here. */
int main(int argc, char **argv) {
    int faults = 1;
    if (argc == 2 && strcmp(argv[1], "--normal") == 0) faults = 0;
    else if (argc > 1 && !(argc == 2 && strcmp(argv[1], "--faults") == 0)) {
        fprintf(stderr, "Usage: %s [--normal|--faults]\n", argv[0]);
        return EXIT_FAILURE;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    int chid = ChannelCreate(0);
    if (chid == -1) { perror("ChannelCreate"); return EXIT_FAILURE; }
    int coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) { perror("ConnectAttach"); ChannelDestroy(chid); return EXIT_FAILURE; }
    SensorNode node;
    int rc = sensor_init(&node, coid, TEST_RELEASES, faults);
    if (rc) { fprintf(stderr, "sensor_init: %s\n", strerror(rc));
        ConnectDetach(coid); ChannelDestroy(chid); return EXIT_FAILURE; }
    TestReceiver receiver = {.chid = chid};
    pthread_t listener, producer;
    rc = pthread_create(&listener, NULL, test_receiver, &receiver);
    if (rc) { fprintf(stderr, "receiver: %s\n", strerror(rc));
        sensor_destroy(&node); ConnectDetach(coid); ChannelDestroy(chid); return EXIT_FAILURE; }
    rc = pthread_create(&producer, NULL, sensor_thread, &node);
    if (rc) { fprintf(stderr, "producer: %s\n", strerror(rc));
        ChannelDestroy(chid); pthread_join(listener, NULL);
        sensor_destroy(&node); ConnectDetach(coid); return EXIT_FAILURE; }
    printf("MEMBER 1 SENSOR TEST | faults %s | period %d ms\n",
           faults ? "ON" : "OFF", SENSOR_PERIOD_MS);
    SensorData d;
    unsigned consumed = 0;
    int result;
    while ((result = sensor_pop(&node, &d)) == 1) {
        consumed++;
        printf("[TEST DATA] #%d T=%d->%d C CO2=%d->%d ppm occupancy=%d anomaly=%d\n",
               d.id, d.raw_temperature, d.temperature, d.raw_co2, d.co2,
               d.occupancy, d.anomaly);
    }
    pthread_join(producer, NULL);
    /* Use the SAME pulse priority as sensor notifications so STOP follows
     * already queued notifications of the same priority. */
    int stop_ok = MsgSendPulse(coid, SENSOR_PULSE_PRIORITY, TEST_STOP, 0) != -1;
    if (!stop_ok) ChannelDestroy(chid); /* Wake receiver on error. */
    pthread_join(listener, NULL);
    sensor_print_summary(&node);
    printf("Test consumer received: %u\n", consumed);
    printf("Test receiver: %u anomaly, %u invalid\n", receiver.anomaly, receiver.invalid);
    const SensorStats *s = &node.stats;
    int pass = result == 0 && stop_ok && !receiver.failed && !s->pulse_errors &&
               s->releases == TEST_RELEASES && s->skipped == (faults ? 6u : 0u) &&
               s->generated == (faults ? 19u : 25u) && s->rejected == (faults ? 1u : 0u) &&
               s->published == consumed && s->dropped == 0 &&
               receiver.anomaly == (faults ? 1u : 0u) && receiver.invalid == (faults ? 1u : 0u) &&
               receiver.anomaly == s->anomaly_pulses && receiver.invalid == s->invalid_pulses;
    printf("Functional test: %s\n", pass ? "PASS" : "FAIL");
    printf("Timing targets: %s (not a guaranteed WCET proof)\n",
           s->deadline_misses || s->budget_overruns ? "MISSED" : "MET");
    sensor_destroy(&node);
    ConnectDetach(coid);
    if (stop_ok) ChannelDestroy(chid);
    return pass ? EXIT_SUCCESS : EXIT_FAILURE;
}
