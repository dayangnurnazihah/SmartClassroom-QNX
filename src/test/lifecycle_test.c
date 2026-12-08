/* TEST ONLY -- coordinated stop and blocked-consumer regression coverage.
 * Separate executable: never link this main() into SmartClassroom. */
#include "sensor_node.h"
#include <sys/netmgr.h>
#include <semaphore.h>
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { SensorNode *node; sem_t entered; unsigned consumed; int result; } Consumer;
static void check(int rc, const char *operation) {
    if (rc) { fprintf(stderr, "%s: %s\n", operation, strerror(rc)); exit(EXIT_FAILURE); }
}
static void join_bounded(pthread_t tid) {
    uint64_t timeout = UINT64_C(1000000000);
    if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_JOIN, NULL, &timeout, NULL) == -1)
        check(errno, "TimerTimeout join");
    check(pthread_join(tid, NULL), "join (one second bound)");
}
static void *consume(void *arg) {
    Consumer *c = arg;
    SensorData d;
    if (sem_post(&c->entered) == -1) check(errno, "sem_post");
    while ((c->result = sensor_pop(c->node, &d)) == 1) c->consumed++;
    return NULL;
}
static void pause_ms(long ms) {
    struct timespec delay = { .tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000L };
    while (nanosleep(&delay, &delay) == -1) if (errno != EINTR) check(errno, "nanosleep");
}
static void require(int ok, const char *name) {
    printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
    if (!ok) exit(EXIT_FAILURE);
}

int main(void) {
    int chid = ChannelCreate(0);
    if (chid == -1) check(errno, "ChannelCreate");
    int coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) check(errno, "ConnectAttach");
    SensorNode node;
    pthread_t producer, consumer;
    SensorData unused;

    check(sensor_init(&node, coid, 100, 0), "sensor_init");
    sensor_request_stop(&node);
    check(pthread_create(&producer, NULL, sensor_thread, &node), "create stopped producer");
    join_bounded(producer);
    require(node.finished && !node.failed && !node.stats.releases &&
            sensor_pop(&node, &unused) == 0, "stop requested before producer starts");
    sensor_destroy(&node);

    check(sensor_init(&node, coid, 100, 0), "sensor_init");
    Consumer c = { .node = &node, .result = -99 };
    if (sem_init(&c.entered, 0, 0) == -1) check(errno, "sem_init");
    check(pthread_create(&consumer, NULL, consume, &c), "create blocked consumer");
    while (sem_wait(&c.entered) == -1) if (errno != EINTR) check(errno, "sem_wait");
    pause_ms(20);
    sensor_request_stop(&node);
    join_bounded(consumer);
    require(c.result == 0 && !c.consumed && !node.count,
            "stop wakes empty-buffer consumer without a producer");
    sensor_destroy(&node);

    check(sensor_init(&node, coid, 100, 0), "sensor_init");
    c.result = -99; c.consumed = 0;
    check(pthread_create(&consumer, NULL, consume, &c), "create consumer");
    check(pthread_create(&producer, NULL, sensor_thread, &node), "create producer");
    pause_ms(250);
    sensor_request_stop(&node);
    sensor_request_stop(&node); /* Repeated stop must not double-count data. */
    join_bounded(consumer);
    join_bounded(producer);
    require(c.result == 0 && node.finished && !node.failed && node.stop_requested &&
            node.stats.releases < 100 && !node.stats.dropped && !node.count &&
            node.stats.published == c.consumed + node.stats.discarded_on_stop,
            "stop terminates live producer and consumer with balanced accounting");
    sensor_destroy(&node);
    if (sem_destroy(&c.entered) == -1) check(errno, "sem_destroy");
    ConnectDetach(coid); ChannelDestroy(chid);
    puts("Lifecycle regression: PASS");
    return EXIT_SUCCESS;
}
