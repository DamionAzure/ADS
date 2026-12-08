/* repro_stall.c — reproduces a client-reported system-wide freeze:
 * N ping-pong pairs hammering a region, plus ONE observer thread that
 * periodically calls ADS_ObserverReadEvents with a LARGE max_events
 * (matching the "Events: 4500/5000" batch sizes seen in real
 * reports). Measures the worst single Send/Receive round trip any
 * ping-pong pair experiences.
 *
 * Usage: ./repro_stall <max_events_per_poll>
 *   e.g. ./repro_stall 4500   (reproduces the bug)
 *        ./repro_stall 128    (small poll -- should NOT stall)
 */
#include "ads.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>

#define ADS_ID 555001
#define NUM_PAIRS 6
static int run_seconds = 12;
/* Atomics, not plain volatile: volatile is not a synchronization primitive,
 * and ThreadSanitizer (correctly) reports a plain-int flag as a data race. */
static int stop_all = 0;

static int stop_flag = 0;
static double worst_ms[NUM_PAIRS];
static int poll_batch = 4500;
static int64_t t_start_ns;

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* One ping-pong pair: process role 'ping' sends then waits for reply;
 * role 'pong' waits for ping then replies. Modeled as two threads per
 * pair, like a real 6-pair workload. */
typedef struct { int pair; } PairArg;

static void *pinger(void *arg) {
    int pair = ((PairArg *)arg)->pair;
    uint8_t ping_drid = (uint8_t)(10 + pair * 2);
    uint8_t pong_drid = (uint8_t)(11 + pair * 2);
    while (!__atomic_load_n(&stop_all, __ATOMIC_RELAXED)) {
        int64_t t0 = now_ns();
        ADS_Send(ADS_ID, (uint8_t)(pair * 2 + 1), (uint8_t)(pair * 2), 0, ping_drid,
                 "call", "heartbeat", "String", "pingMsg", "x", 1);
        ADSMessage msg;
        while (ADS_Receive(ADS_ID, 0, pong_drid, &msg) != ADS_OK) {
            if (__atomic_load_n(&stop_all, __ATOMIC_RELAXED)) return NULL;
            sched_yield();
        }
        ADS_FreeMessage(&msg);
        int64_t t1 = now_ns();
        double ms = (double)(t1 - t0) / 1e6;
        if (ms > worst_ms[pair]) worst_ms[pair] = ms;
        if (ms > 5.0) {
            printf("[STALL] t=%.3fs pair=%d round_trip=%.2fms\n",
                   (double)(t0 - t_start_ns) / 1e9, pair, ms);
        }
    }
    return NULL;
}

static void *ponger(void *arg) {
    int pair = ((PairArg *)arg)->pair;
    uint8_t ping_drid = (uint8_t)(10 + pair * 2);
    uint8_t pong_drid = (uint8_t)(11 + pair * 2);
    while (!__atomic_load_n(&stop_all, __ATOMIC_RELAXED)) {
        ADSMessage msg;
        while (ADS_Receive(ADS_ID, 0, ping_drid, &msg) != ADS_OK) {
            if (__atomic_load_n(&stop_all, __ATOMIC_RELAXED)) return NULL;
            sched_yield();
        }
        ADS_FreeMessage(&msg);
        ADS_Send(ADS_ID, (uint8_t)(pair * 2), (uint8_t)(pair * 2 + 1), 0, pong_drid,
                 "reply", "heartbeat", "String", "pongMsg", "y", 1);
    }
    return NULL;
}

static void *observer(void *arg) {
    (void)arg;
    ADS_ObserverAttach(ADS_ID, 8192);
    ADSEvent *buf = malloc(sizeof(ADSEvent) * (size_t)poll_batch);
    uint64_t after = 0, dropped;
    while (!__atomic_load_n(&stop_flag, __ATOMIC_RELAXED)) {
        int got = ADS_ObserverReadEvents(ADS_ID, after, buf, poll_batch, &dropped);
        if (got > 0) after = buf[got - 1].seq;
        usleep(2000); /* poll every 2ms, like a real capture tool */
    }
    free(buf);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1) poll_batch = atoi(argv[1]);
    if (argc > 2) run_seconds = atoi(argv[2]);
    printf("poll_batch = %d events per ADS_ObserverReadEvents call, run_seconds = %d\n", poll_batch, run_seconds);

    remove("/dev/shm/ads_555001_hdr");
    remove("/dev/shm/ads_555001_arena");
    remove("/dev/shm/ads_555001_events");
    if (ADS_Create(ADS_ID, ADS_MODE_DYNAMIC, 0) != ADS_OK) { printf("create failed\n"); return 1; }

    pthread_t pingers[NUM_PAIRS], pongers[NUM_PAIRS], obs;
    PairArg args[NUM_PAIRS];
    for (int i = 0; i < NUM_PAIRS; i++) { args[i].pair = i; worst_ms[i] = 0; }

    int have_observer = (poll_batch > 0);
    t_start_ns = now_ns();
    if (have_observer) {
        pthread_create(&obs, NULL, observer, NULL);
        usleep(50000); /* let the observer attach first */
    } else {
        printf("(no observer attached this run -- clean baseline)\n");
    }

    for (int i = 0; i < NUM_PAIRS; i++) {
        pthread_create(&pongers[i], NULL, ponger, &args[i]);
        pthread_create(&pingers[i], NULL, pinger, &args[i]);
    }

    sleep((unsigned int)run_seconds);
    __atomic_store_n(&stop_all, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < NUM_PAIRS; i++) {
        pthread_join(pingers[i], NULL);
        pthread_join(pongers[i], NULL);
    }
    __atomic_store_n(&stop_flag, 1, __ATOMIC_RELAXED);
    if (have_observer) pthread_join(obs, NULL);

    double overall_worst = 0;
    for (int i = 0; i < NUM_PAIRS; i++) {
        printf("pair %d worst round trip: %.2f ms\n", i, worst_ms[i]);
        if (worst_ms[i] > overall_worst) overall_worst = worst_ms[i];
    }
    printf("OVERALL WORST ROUND TRIP: %.2f ms\n", overall_worst);

    ADS_Destroy(ADS_ID);
    return 0;
}
