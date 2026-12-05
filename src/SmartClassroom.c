
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <sched.h>
#include <string.h>

#define TOTAL_READINGS 20
#define BUFFER_SIZE 8
#define PERIOD_MS 100
#define DEADLINE_MS 50

typedef struct {
    int id;
    int temperature;
    int co2;
    int occupancy;
    struct timespec timestamp;
} SensorData;

// Ring buffer
SensorData buffer[BUFFER_SIZE];

int head = 0;
int tail = 0;
int count = 0;
int finished = 0;
int dropped = 0;

pthread_mutex_t mutex;
pthread_cond_t condition =
    PTHREAD_COND_INITIALIZER;

// Timing results
double maxExecution = 0;
double maxResponse = 0;
int deadlineMisses = 0;
int processed = 0;

// Calculate elapsed time in milliseconds
double elapsed_ms(struct timespec start,
                  struct timespec end) {

    return (end.tv_sec - start.tv_sec) * 1000.0
         + (end.tv_nsec - start.tv_nsec) / 1000000.0;
}

// Set real-time thread priority
void set_priority(int priority, const char *name) {

    struct sched_param param = {0};
    param.sched_priority = priority;

    int result = pthread_setschedparam(
        pthread_self(), SCHED_FIFO, &param);

    if (result != 0) {
        fprintf(stderr, "[%s] Scheduling error: %s\n",
                name, strerror(result));
        exit(EXIT_FAILURE);
    }

    printf("[%s] SCHED_FIFO priority: %d\n",
           name, priority);
}

// MEMBER 1: SENSOR THREAD
void *sensor_thread(void *arg) {

    set_priority(20, "SENSOR");

    timer_t timerID;
    struct sigevent event;
    struct itimerspec timerSpec = {0};
    sigset_t signals;

    sigemptyset(&signals);
    sigaddset(&signals, SIGUSR1);

    // Create periodic POSIX timer
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = SIGUSR1;

    if (timer_create(CLOCK_MONOTONIC,
                     &event, &timerID) == -1) {
        perror("timer_create");
        exit(EXIT_FAILURE);
    }

    // Timer expires every 100 ms
    timerSpec.it_value.tv_nsec =
        PERIOD_MS * 1000000L;

    timerSpec.it_interval =
        timerSpec.it_value;

    if (timer_settime(timerID, 0,
                      &timerSpec, NULL) == -1) {
        perror("timer_settime");
        exit(EXIT_FAILURE);
    }

    for (int i = 0; i < TOTAL_READINGS; i++) {

        int receivedSignal;

        int rc = sigwait(&signals, &receivedSignal);

        if (rc != 0) {
            fprintf(stderr, "sigwait: %s\n", strerror(rc));
            exit(EXIT_FAILURE);
        }

        SensorData data;

        clock_gettime(CLOCK_MONOTONIC,
                      &data.timestamp);

        data.id = i + 1;
        data.temperature = 20 + rand() % 16;
        data.co2 = 400 + rand() % 1201;
        data.occupancy = rand() % 41;

        pthread_mutex_lock(&mutex);

        if (count < BUFFER_SIZE) {

            buffer[head] = data;

            head = (head + 1) % BUFFER_SIZE;
            count++;

            pthread_cond_signal(&condition);

        } else {
            dropped++;
        }

        pthread_mutex_unlock(&mutex);
    }

    timer_delete(timerID);

    pthread_mutex_lock(&mutex);

    finished = 1;
    pthread_cond_signal(&condition);

    pthread_mutex_unlock(&mutex);

    return NULL;
}

// MEMBER 2: ACTUATOR THREAD
void *actuator_thread(void *arg) {

    set_priority(30, "ACTUATOR");

    while (1) {

        pthread_mutex_lock(&mutex);

        while (count == 0 && !finished) {
            pthread_cond_wait(&condition, &mutex);
        }

        if (count == 0 && finished) {
            pthread_mutex_unlock(&mutex);
            break;
        }

        // Consume reading
        SensorData data = buffer[tail];

        tail = (tail + 1) % BUFFER_SIZE;
        count--;

        pthread_mutex_unlock(&mutex);

        struct timespec start, end;

        clock_gettime(CLOCK_MONOTONIC, &start);

        // Actuator logic
        int ventilation =
            data.co2 > 1000 ||
            data.temperature > 30;

        int warning = data.co2 > 1400;

        clock_gettime(CLOCK_MONOTONIC, &end);

        double execution =
            elapsed_ms(start, end);

        double response =
            elapsed_ms(data.timestamp, end);

        if (execution > maxExecution) {
            maxExecution = execution;
        }

        if (response > maxResponse) {
            maxResponse = response;
        }

        if (response > DEADLINE_MS) {
            deadlineMisses++;
        }

        processed++;

        printf("\n[SENSOR] Reading %d\n", data.id);

        printf("Temperature: %d C | CO2: %d ppm\n",
               data.temperature, data.co2);

        printf("Occupancy: %d people\n",
               data.occupancy);

        printf("[ACTUATOR] Ventilation: %s\n",
               ventilation ? "ON" : "OFF");

        if (warning) {
            printf("[ACTUATOR] High CO2 warning!\n");
        }

        printf("[TIMING] Execution: %.3f ms\n",
               execution);

        printf("[TIMING] Response: %.3f ms\n",
               response);

        printf("[TIMING] Deadline: %s\n",
               response <= DEADLINE_MS
               ? "MET" : "MISSED");

        fflush(stdout);
    }

    return NULL;
}

int main(void) {

    pthread_t sensor;
    pthread_t actuator;
    pthread_mutexattr_t attr;
    sigset_t signals;

    srand(time(NULL));

    // Block timer signal before creating threads
    sigemptyset(&signals);
    sigaddset(&signals, SIGUSR1);

    if (pthread_sigmask(SIG_BLOCK, &signals, NULL) != 0) {
        fprintf(stderr, "Signal mask setup failed\n");
        return EXIT_FAILURE;
    }

    // Enable priority inheritance
    if (pthread_mutexattr_init(&attr) != 0 ||
        pthread_mutexattr_setprotocol(
            &attr, PTHREAD_PRIO_INHERIT) != 0 ||
        pthread_mutex_init(&mutex, &attr) != 0) {

        fprintf(stderr, "Mutex setup failed\n");
        return EXIT_FAILURE;
    }

    pthread_mutexattr_destroy(&attr);

    printf("Smart Classroom Real-Time System\n");
    printf("--------------------------------\n");

    // Start concurrent threads
    if (pthread_create(&actuator, NULL,
                       actuator_thread, NULL) != 0 ||
        pthread_create(&sensor, NULL,
                       sensor_thread, NULL) != 0) {

        fprintf(stderr, "Thread creation failed\n");
        return EXIT_FAILURE;
    }

    pthread_join(sensor, NULL);
    pthread_join(actuator, NULL);

    // Final timing report
    printf("\n===== TIMING SUMMARY =====\n");

    printf("Generated readings: %d\n",
           TOTAL_READINGS);

    printf("Processed readings: %d\n", processed);

    printf("Dropped readings: %d\n", dropped);

    printf("Maximum observed execution: %.3f ms\n",
           maxExecution);

    printf("Maximum observed response: %.3f ms\n",
           maxResponse);

    printf("Deadline misses: %d\n", deadlineMisses);

    printf("Simulation completed.\n");

    pthread_mutex_destroy(&mutex);
    pthread_cond_destroy(&condition);

    return 0;
}
