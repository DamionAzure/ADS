/* ads_thread_bench.c -- multi-THREADED contention benchmark for ADS.
 *
 * Every other load generator in this project (ping/pong,
 * ads_bench.c, windows_sweep.sh) drives concurrency via separate OS
 * PROCESSES, each single-threaded. ads_synchronizer.c's own header
 * comment describes a real fairness bug that was found specifically
 * "with several threads doing tight-loop critical sections" -- and
 * fixed with a test-then-test-and-set backoff pattern. Multi-process
 * concurrency never actually exercises that code path the same way:
 * different scheduling class than sibling threads, no shared
 * cache-line ownership history the way threads in one process have.
 * This tool tests the thing the bug report was actually about.
 *
 * Design: ONE process, N pthreads, ALL hammering the exact same
 * single address (dbid=0, drid=0) in a tight reserve/release loop --
 * the specific operation ads_synchronizer.c's comment names ("RTP
 * reserve/release"), and the simplest way to force every thread
 * through the SAME region-level spinlock as often as possible
 * (genuinely contended, not just concurrent on different addresses
 * that might not even share a cache line).
 *
 * Cross-platform via pthreads, not a Linux/Windows #ifdef split:
 * ads_region.c itself already relies on pthread_mutex_t working under
 * MinGW/UCRT64 via winpthreads (see its own comment), so this uses
 * the same pthread API on both platforms rather than adding a second
 * threading model just for this tool.
 *
 * Reports, per run: aggregate ops/sec, and a FAIRNESS RATIO
 * (min_iterations / max_iterations across all threads) -- directly
 * measuring the exact failure mode ads_synchronizer.c's own comment
 * describes: "some threads getting hundreds of iterations in 3
 * seconds while others got exactly 1." A ratio near 1.0 means every
 * thread got a roughly even share of the lock (the documented fix is
 * holding); a ratio near 0 means one or more threads are being
 * starved -- either the fix isn't as effective as its own comment
 * claims, or this specific workload (single address, maximum
 * contention) found a harder case than whatever the original stress
 * test used.
 *
 * Usage: ads_thread_bench <region_id> <num_threads> <duration_s>
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <math.h>
#include "ads.h"

typedef struct {
    int64_t region_id;
    int thread_idx;
    volatile int *stop_flag;
    long iterations;
    long reserve_ok;
    long reserve_conflict;
} ThreadArg;

static void *worker(void *arg_) {
    ThreadArg *arg = (ThreadArg *)arg_;
    uint8_t owner = (uint8_t)(arg->thread_idx & 0xFF);
    while (!*(arg->stop_flag)) {
        int rc = ADS_ReserveRange(arg->region_id, 0, 0, 0, owner);
        if (rc == ADS_OK) {
            arg->reserve_ok++;
            ADS_ReleaseRange(arg->region_id, 0, 0, 0, owner);
        } else {
            arg->reserve_conflict++;
        }
        arg->iterations++;
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <region_id> <num_threads> <duration_s>\n", argv[0]);
        return 1;
    }
    int64_t region_id = atoll(argv[1]);
    int n = atoi(argv[2]);
    int duration_s = atoi(argv[3]);

    if (n < 1 || n > 256) {
        fprintf(stderr, "num_threads must be 1..256\n");
        return 1;
    }

    int rc = ADS_Create(region_id, ADS_MODE_STATIC, 1024 * 1024);
    if (rc != ADS_OK && rc != ADS_ERR_ALREADY_EXISTS) {
        fprintf(stderr, "ADS_Create failed: rc=%d\n", rc);
        return 1;
    }
    if (rc == ADS_ERR_ALREADY_EXISTS) {
        rc = ADS_Attach(region_id);
        if (rc != ADS_OK) {
            fprintf(stderr, "ADS_Attach failed: rc=%d\n", rc);
            return 1;
        }
    }

    volatile int stop_flag = 0;
    pthread_t *threads = malloc(sizeof(pthread_t) * (size_t)n);
    ThreadArg *args = malloc(sizeof(ThreadArg) * (size_t)n);
    if (!threads || !args) {
        fprintf(stderr, "allocation failed\n");
        return 1;
    }

    for (int i = 0; i < n; i++) {
        args[i].region_id = region_id;
        args[i].thread_idx = i;
        args[i].stop_flag = &stop_flag;
        args[i].iterations = 0;
        args[i].reserve_ok = 0;
        args[i].reserve_conflict = 0;
        if (pthread_create(&threads[i], NULL, worker, &args[i]) != 0) {
            fprintf(stderr, "pthread_create failed for thread %d\n", i);
            return 1;
        }
    }

    sleep((unsigned)duration_s);
    stop_flag = 1;

    for (int i = 0; i < n; i++) {
        pthread_join(threads[i], NULL);
    }

    long total = 0, min_it = -1, max_it = 0;
    long min_ok = -1, max_ok = 0;
    double sum = 0.0;
    for (int i = 0; i < n; i++) {
        total += args[i].iterations;
        sum += (double)args[i].iterations;
        if (min_it < 0 || args[i].iterations < min_it) min_it = args[i].iterations;
        if (args[i].iterations > max_it) max_it = args[i].iterations;
        if (min_ok < 0 || args[i].reserve_ok < min_ok) min_ok = args[i].reserve_ok;
        if (args[i].reserve_ok > max_ok) max_ok = args[i].reserve_ok;
    }
    double mean = sum / n;
    double variance = 0.0;
    for (int i = 0; i < n; i++) {
        double d = (double)args[i].iterations - mean;
        variance += d * d;
    }
    variance /= n;
    double stddev = variance > 0 ? sqrt(variance) : 0.0;
    /* Two DIFFERENT fairness questions, deliberately kept separate:
     * "did every thread get roughly the same number of spin attempts"
     * (attempt_fairness_ratio) vs. "did every thread actually WIN the
     * reservation roughly equally often" (win_fairness_ratio). A real
     * run surfaced why this distinction matters: one thread had
     * iterations in the same ballpark as its siblings but reserve_ok
     * of literally 1-3 out of 600k+ attempts -- attempt_fairness_ratio
     * alone would have called that thread "fairly treated" when it was
     * actually being starved of the thing that matters (ever actually
     * acquiring the lock/reservation), not just of CPU time to try. */
    double attempt_fairness_ratio = max_it > 0 ? (double)min_it / (double)max_it : 0.0;
    double win_fairness_ratio = max_ok > 0 ? (double)min_ok / (double)max_ok : 0.0;
    double ops_per_sec = (double)total / duration_s;

    fprintf(stderr, "== ads_thread_bench: %d threads, region %lld, %ds ==\n",
            n, (long long)region_id, duration_s);
    fprintf(stderr, "  total_ops=%ld ops/sec=%.1f\n", total, ops_per_sec);
    fprintf(stderr, "  per-thread iterations: min=%ld max=%ld mean=%.1f stddev=%.1f\n",
            min_it, max_it, mean, stddev);
    fprintf(stderr, "  per-thread reserve_ok: min=%ld max=%ld\n", min_ok, max_ok);
    fprintf(stderr, "  ATTEMPT FAIRNESS (iterations min/max): %.4f  (equal chance to try)\n",
            attempt_fairness_ratio);
    fprintf(stderr, "  WIN FAIRNESS (reserve_ok min/max):     %.4f  (equal chance to actually succeed -- the metric that matters more)\n",
            win_fairness_ratio);

    for (int i = 0; i < n; i++) {
        fprintf(stderr, "    thread[%02d] iterations=%ld reserve_ok=%ld reserve_conflict=%ld\n",
                i, args[i].iterations, args[i].reserve_ok, args[i].reserve_conflict);
    }

    /* Machine-readable line for a sweep script to collect. */
    printf("CSV,%d,%d,%ld,%.2f,%ld,%ld,%.2f,%.2f,%.4f,%ld,%ld,%.4f\n",
           n, duration_s, total, ops_per_sec, min_it, max_it, mean, stddev,
           attempt_fairness_ratio, min_ok, max_ok, win_fairness_ratio);

    free(threads);
    free(args);
    return 0;
}
