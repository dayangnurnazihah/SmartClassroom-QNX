/* TEST ONLY -- controlled SIL stress harness, excluded from production main.
 * Shared classroom warning-event count: two telemetry workers update it, a
 * low-priority telemetry snapshot holds its mutex, and a high-priority
 * controller reads it while a medium-priority analytics worker consumes CPU.
 *
 * Two interacting problems on the SAME data:
 * (1) Split read/modify/write loses one warning event (a logical race).
 * (2) A low-priority lock owner delays the high-priority reader under load.
 * Resolved: whole-transaction locking + PTHREAD_PRIO_INHERIT.
 * All individual accesses are mutex-protected even in baseline: this exposes
 * a deterministic lost update without invoking a C-language data race/UB.
 * The race and contention are staged to make the experiment reproducible.
 */
#include <pthread.h>
#include <semaphore.h>
#include <sys/neutrino.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sched.h>
#include <time.h>

#define LOW_PRIORITY 10
#define MEDIUM_PRIORITY 20
#define HIGH_PRIORITY 30
#define HARNESS_PRIORITY 40
#define LOW_CPU_MS 8.0
#define MEDIUM_CPU_MS 40.0
#define CONTROL_DEADLINE_MS 20.0

typedef struct {
    pthread_mutex_t resource;
    pthread_barrier_t both_read;
    sem_t low_locked, high_start, medium_start;
    int resolved, warning_events, observed_events;
    double high_wait_ms;
    struct timespec low_acquired, low_released, high_requested, high_completed;
} Demo;

static void check(int rc, const char *operation) {
    if (rc) { fprintf(stderr, "%s: %s\n", operation, strerror(rc)); exit(EXIT_FAILURE); }
}
static void now(clockid_t clock, struct timespec *t) {
    if (clock_gettime(clock, t) == -1) check(errno, "clock_gettime");
}
static double elapsed_ms(struct timespec a, struct timespec b) {
    return (b.tv_sec - a.tv_sec) * 1000.0 + (b.tv_nsec - a.tv_nsec) / 1000000.0;
}
static void setup_worker(int priority) {
    /* Each worker pins itself: _NTO_TCTL_RUNMASK is not inherited. */
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)1) == -1)
        check(errno, "CPU 0 affinity (target must permit this runmask)");
    struct sched_param p = { .sched_priority = priority };
    check(pthread_setschedparam(pthread_self(), SCHED_FIFO, &p), "SCHED_FIFO");
}
static void wait_sem(sem_t *s) {
    while (sem_wait(s) == -1) { if (errno != EINTR) check(errno, "sem_wait"); }
}
static void post(sem_t *s) { if (sem_post(s) == -1) check(errno, "sem_post"); }
static void busy_cpu(double ms) {
    struct timespec start, end;
    now(CLOCK_THREAD_CPUTIME_ID, &start);
    do { now(CLOCK_THREAD_CPUTIME_ID, &end); } while (elapsed_ms(start, end) < ms);
}
static void join_bounded(pthread_t tid) {
    uint64_t ns = UINT64_C(3000000000);
    if (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_JOIN, NULL, &ns, NULL) == -1)
        check(errno, "join timeout setup");
    check(pthread_join(tid, NULL), "pthread_join (3 second bound)");
}

static void *record_warning(void *arg) {
    Demo *d = arg;
    check(pthread_mutex_lock(&d->resource), "race mutex lock");
    int snapshot = d->warning_events;
    if (!d->resolved) {
        check(pthread_mutex_unlock(&d->resource), "split transaction unlock");
        int rc = pthread_barrier_wait(&d->both_read);
        if (rc != PTHREAD_BARRIER_SERIAL_THREAD) check(rc, "race barrier");
        /* Both workers read 0 before either writes 1: one update is lost. */
        check(pthread_mutex_lock(&d->resource), "split transaction relock");
    }
    d->warning_events = snapshot + 1;
    check(pthread_mutex_unlock(&d->resource), "race mutex unlock");
    return NULL;
}
static void *telemetry_snapshot(void *arg) {
    Demo *d = arg;
    setup_worker(LOW_PRIORITY);
    check(pthread_mutex_lock(&d->resource), "low resource lock");
    now(CLOCK_MONOTONIC, &d->low_acquired);
    /* Wake the priority-40 coordinator while still owning the mutex. */
    post(&d->low_locked);
    busy_cpu(LOW_CPU_MS);
    now(CLOCK_MONOTONIC, &d->low_released);
    check(pthread_mutex_unlock(&d->resource), "low resource unlock");
    return NULL;
}
static void *analytics_load(void *arg) {
    Demo *d = arg;
    setup_worker(MEDIUM_PRIORITY);
    wait_sem(&d->medium_start);
    busy_cpu(MEDIUM_CPU_MS);
    return NULL;
}
static void *control_reader(void *arg) {
    Demo *d = arg;
    setup_worker(HIGH_PRIORITY);
    wait_sem(&d->high_start);
    now(CLOCK_MONOTONIC, &d->high_requested);
    check(pthread_mutex_lock(&d->resource), "high resource lock");
    d->observed_events = d->warning_events;
    now(CLOCK_MONOTONIC, &d->high_completed);
    check(pthread_mutex_unlock(&d->resource), "high resource unlock");
    d->high_wait_ms = elapsed_ms(d->high_requested, d->high_completed);
    return NULL;
}
static void stamp(const char *label, struct timespec t) {
    printf("[MONOTONIC] %s=%lld.%09ld\n", label, (long long)t.tv_sec, t.tv_nsec);
}

int main(int argc, char **argv) {
    if (argc != 2 || (strcmp(argv[1], "--baseline") && strcmp(argv[1], "--resolved"))) {
        fprintf(stderr, "Usage: %s --baseline|--resolved\n", argv[0]); return EXIT_FAILURE;
    }
    Demo d = { .resolved = !strcmp(argv[1], "--resolved") };
    setup_worker(HARNESS_PRIORITY);
    pthread_mutexattr_t attr;
    check(pthread_mutexattr_init(&attr), "mutexattr_init");
    check(pthread_mutexattr_setprotocol(&attr, d.resolved ? PTHREAD_PRIO_INHERIT : PTHREAD_PRIO_NONE),
          "mutex protocol");
    check(pthread_mutex_init(&d.resource, &attr), "resource mutex init");
    check(pthread_mutexattr_destroy(&attr), "mutexattr_destroy");
    check(pthread_barrier_init(&d.both_read, NULL, 2), "barrier init");
    if (sem_init(&d.low_locked, 0, 0) == -1 || sem_init(&d.high_start, 0, 0) == -1 ||
        sem_init(&d.medium_start, 0, 0) == -1) check(errno, "sem_init");
    pthread_t writers[2], low, medium, high;
    for (int i = 0; i < 2; i++)
        check(pthread_create(&writers[i], NULL, record_warning, &d), "create warning worker");
    for (int i = 0; i < 2; i++) join_bounded(writers[i]);

    check(pthread_create(&low, NULL, telemetry_snapshot, &d), "create low");
    check(pthread_create(&medium, NULL, analytics_load, &d), "create medium");
    check(pthread_create(&high, NULL, control_reader, &d), "create high");
    wait_sem(&d.low_locked);
    /* Coordinator remains priority 40 on CPU 0 while releasing both workers.
     * Once it blocks in join, high runs first and blocks on low's mutex.
     * NONE: medium preempts low. INHERIT: low inherits high's priority. */
    post(&d.medium_start);
    post(&d.high_start);
    join_bounded(high);
    join_bounded(low);
    join_bounded(medium);
    printf("SIL CONCURRENCY DEMO: %s | CPU 0 | FIFO low=%d medium=%d high=%d coordinator=%d\n",
           d.resolved ? "RESOLVED" : "BASELINE", LOW_PRIORITY, MEDIUM_PRIORITY,
           HIGH_PRIORITY, HARNESS_PRIORITY);
    printf("Resource protocol: %s | fixed work: low=%.1f CPU ms, medium=%.1f CPU ms\n",
           d.resolved ? "PRIO_INHERIT" : "PRIO_NONE", LOW_CPU_MS, MEDIUM_CPU_MS);
    printf("Warning events: expected=2 actual=%d | high-priority reader saw=%d\n",
           d.warning_events, d.observed_events);
    printf("Control warning decision (two events required): %s\n",
           d.observed_events >= 2 ? "ON" : "OFF (lost update suppressed warning)");
    printf("High-priority mutex acquisition + read: %.3f ms | demo deadline %.1f ms | %s\n",
           d.high_wait_ms, CONTROL_DEADLINE_MS,
           d.high_wait_ms <= CONTROL_DEADLINE_MS ? "MET" : "MISSED");
    stamp("low_acquired", d.low_acquired); stamp("high_requested", d.high_requested);
    stamp("low_before_unlock", d.low_released); stamp("high_completed", d.high_completed);
    int pass = d.resolved ? d.observed_events == 2 && d.high_wait_ms <= CONTROL_DEADLINE_MS
                          : d.observed_events == 1 && d.high_wait_ms > CONTROL_DEADLINE_MS;
    printf("Experiment: %s (%s)\n", pass ? "PASS" : "FAIL / INCONCLUSIVE",
           d.resolved ? "correct count and deadline required" : "lost update and deadline miss required");
    check(pthread_barrier_destroy(&d.both_read), "barrier destroy");
    check(pthread_mutex_destroy(&d.resource), "resource destroy");
    if (sem_destroy(&d.low_locked) == -1 || sem_destroy(&d.high_start) == -1 ||
        sem_destroy(&d.medium_start) == -1) check(errno, "sem_destroy");
    return pass ? EXIT_SUCCESS : EXIT_FAILURE;
}
