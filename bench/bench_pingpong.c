/* bench_pingpong.c -- reproducible ADS round-trip latency.
 *
 * Measures what ADS_BENCHMARK_RESULTS.md calls Test 1 / Test 4: N pairs of
 * SEPARATE OS PROCESSES, each pair doing ping -> pong -> ping over real
 * shared memory using only the public ADS API. One round trip =
 *     ping: ADS_Send(call)  ........  pong: ADS_Receive + ADS_Send(reply)
 *     ping: poll ADS_Receive until the reply arrives
 * timed on the ping side with CLOCK_MONOTONIC, warm-up discarded.
 *
 *   bench_pingpong [--pairs N] [--rounds R] [--warmup W] [--payload BYTES]
 *                  [--wait auto|spin|yield] [--id REGION_ID] [--csv]
 *
 * --wait: how a process polls for its message.
 *   spin  : busy-poll (right when every process has its own core)
 *   yield : sched_yield() between polls (needed when processes outnumber
 *           cores -- a pure spin can livelock there). This is what the
 *           published results used, on a 1-core sandbox.
 *   auto  : spin if online CPUs >= 2*pairs, else yield. The choice is
 *           printed, so a result is never ambiguous about it.
 * Payloads over 398 bytes spill to the overflow arena (that's a feature
 * worth measuring: try --payload 1000).
 *
 * Internal roles (--role ping|pong --pair i) are how the parent re-execs
 * itself, so every participant is a genuinely separate process that does a
 * real fresh ADS_Attach -- not a fork()ed copy sharing the parent's table.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include <sys/wait.h>
#include "ads.h"

typedef struct {
    int pairs, rounds, warmup, payload, spin;   /* spin: 1=busy, 0=yield */
    int64_t id;
    int csv;
} Cfg;

static uint64_t now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static inline void wait_a_bit(int spin) { if (!spin) sched_yield(); }

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static uint64_t pct(const uint64_t *sorted, size_t n, double p) {
    size_t i = (size_t)((double)(n - 1) * p / 100.0 + 0.5);
    return sorted[i];
}

/* Addressing: pair i uses dbid = i+1, because dbid 0 + drid 0 together mean
 * "auto-assign" to ADS_Send, so an explicit address can never be 0:0. The
 * call goes to (i+1):0 and the reply comes back on (i+1):1.               */

/* ── pong: echo every "call" at (pair,0) back to (pair,1); stop on "stop" ── */
static int role_pong(const Cfg *c, int pair) {
    for (int tries = 0; ADS_Attach(c->id) != ADS_OK; tries++) {
        if (tries > 5000) { fprintf(stderr, "pong: attach failed\n"); return 1; }
        usleep(1000);
    }
    ADSMessage m;
    for (;;) {
        int rc = ADS_Receive(c->id, (uint8_t)(pair + 1), 0, &m);
        if (rc == ADS_OK) {
            int stop = strcmp(m.verb, "stop") == 0;
            if (!stop) {
                int32_t a = ADS_Send(c->id, 2, 1, (uint8_t)(pair + 1), 1, "reply", "pong", "string", "k", m.value, m.value_len);
                if (a < 0) { fprintf(stderr, "pong: send failed %d\n", a); ADS_FreeMessage(&m); return 1; }
            }
            ADS_FreeMessage(&m);
            if (stop) { ADS_Destroy(c->id); return 0; }   /* detach: gives back our lease */
        } else {
            wait_a_bit(c->spin);
        }
    }
}

/* ── ping: time `rounds` round trips; write raw samples (ns) to stdout ── */
static int role_ping(const Cfg *c, int pair) {
    for (int tries = 0; ADS_Attach(c->id) != ADS_OK; tries++) {
        if (tries > 5000) { fprintf(stderr, "ping: attach failed\n"); return 1; }
        usleep(1000);
    }
    char *payload = (char *)malloc((size_t)c->payload + 1);
    memset(payload, 'x', (size_t)c->payload);
    uint64_t *samples = (uint64_t *)malloc(sizeof(uint64_t) * (size_t)c->rounds);
    uint64_t failures = 0;
    ADSMessage m;
    for (int i = 0; i < c->warmup + c->rounds; i++) {
        uint64_t t0 = now_ns();
        int32_t a = ADS_Send(c->id, 1, 2, (uint8_t)(pair + 1), 0, "call", "ping", "string", "k", payload, (uint32_t)c->payload);
        if (a < 0) { failures++; continue; }
        for (;;) {
            int rc = ADS_Receive(c->id, (uint8_t)(pair + 1), 1, &m);
            if (rc == ADS_OK) break;
            wait_a_bit(c->spin);
        }
        uint64_t t1 = now_ns();
        if (m.value_len != (uint32_t)c->payload) failures++;
        ADS_FreeMessage(&m);
        if (i >= c->warmup) samples[i - c->warmup] = t1 - t0;
    }
    ADS_Send(c->id, 1, 2, (uint8_t)(pair + 1), 0, "stop", "stop", "string", "k", "", 0);
    uint64_t hdr[2] = { (uint64_t)c->rounds, failures };
    if (fwrite(hdr, sizeof hdr, 1, stdout) != 1 ||
        fwrite(samples, sizeof(uint64_t), (size_t)c->rounds, stdout) != (size_t)c->rounds) return 1;
    fflush(stdout);
    free(samples); free(payload);
    ADS_Destroy(c->id);          /* detach: gives back our lease so the parent's Destroy is last-out */
    return 0;
}

static void cpu_model(char *out, size_t n) {
    snprintf(out, n, "unknown");
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f))
        if (strncmp(line, "model name", 10) == 0) {
            char *p = strchr(line, ':');
            if (p) { snprintf(out, n, "%s", p + 2); out[strcspn(out, "\n")] = 0; }
            break;
        }
    fclose(f);
}

int main(int argc, char **argv) {
    Cfg c = { .pairs = 1, .rounds = 20000, .warmup = 1000, .payload = 16, .spin = -1, .id = 424242, .csv = 0 };
    const char *role = NULL; int pair = 0; const char *wait_mode = "auto";
    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--pairs")   && i + 1 < argc) c.pairs   = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rounds")  && i + 1 < argc) c.rounds  = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--warmup")  && i + 1 < argc) c.warmup  = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--payload") && i + 1 < argc) c.payload = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--id")      && i + 1 < argc) c.id      = atoll(argv[++i]);
        else if (!strcmp(argv[i], "--wait")    && i + 1 < argc) wait_mode = argv[++i];
        else if (!strcmp(argv[i], "--role")    && i + 1 < argc) role      = argv[++i];
        else if (!strcmp(argv[i], "--pair")    && i + 1 < argc) pair      = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--csv")) c.csv = 1;
        else { fprintf(stderr, "unknown/incomplete option: %s (see the header comment)\n", argv[i]); return 2; }
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (!strcmp(wait_mode, "spin")) c.spin = 1;
    else if (!strcmp(wait_mode, "yield")) c.spin = 0;
    else c.spin = (ncpu >= 2L * c.pairs) ? 1 : 0;
    if (c.pairs < 1 || c.pairs > 254 || c.rounds < 10 || c.payload < 0 || c.payload > 100000) { fprintf(stderr, "bad parameters\n"); return 2; }

    if (role) return !strcmp(role, "ping") ? role_ping(&c, pair) : role_pong(&c, pair);

    /* ── parent: own the region, spawn 2*pairs processes, aggregate ── */
    int rc = ADS_Create(c.id, ADS_MODE_DYNAMIC, 0);
    if (rc != ADS_OK) { fprintf(stderr, "ADS_Create(%lld) failed: %d (stale region? remove /dev/shm/ads_%lld_*)\n", (long long)c.id, rc, (long long)c.id); return 1; }

    char b_pairs[16], b_rounds[16], b_warm[16], b_pay[16], b_id[32], b_pair[16];
    snprintf(b_pairs, sizeof b_pairs, "%d", c.pairs); snprintf(b_rounds, sizeof b_rounds, "%d", c.rounds);
    snprintf(b_warm, sizeof b_warm, "%d", c.warmup);  snprintf(b_pay, sizeof b_pay, "%d", c.payload);
    snprintf(b_id, sizeof b_id, "%lld", (long long)c.id);
    const char *w = c.spin ? "spin" : "yield";

    pid_t pongs[255], pings[255]; int pipes[255];
    for (int p = 0; p < c.pairs; p++) {
        snprintf(b_pair, sizeof b_pair, "%d", p);
        if ((pongs[p] = fork()) == 0) {
            execl("/proc/self/exe", argv[0], "--role", "pong", "--pair", b_pair, "--id", b_id, "--wait", w, "--pairs", b_pairs, (char *)NULL);
            _exit(127);
        }
        int fds[2]; if (pipe(fds) != 0) return 1;
        if ((pings[p] = fork()) == 0) {
            dup2(fds[1], 1); close(fds[0]); close(fds[1]);
            execl("/proc/self/exe", argv[0], "--role", "ping", "--pair", b_pair, "--id", b_id, "--wait", w, "--pairs", b_pairs,
                  "--rounds", b_rounds, "--warmup", b_warm, "--payload", b_pay, (char *)NULL);
            _exit(127);
        }
        close(fds[1]); pipes[p] = fds[0];
    }

    size_t total = 0, cap = (size_t)c.pairs * (size_t)c.rounds;
    uint64_t *all = (uint64_t *)malloc(sizeof(uint64_t) * cap), failures = 0;
    int bad = 0;
    for (int p = 0; p < c.pairs; p++) {
        uint64_t hdr[2]; size_t got = 0; char *dst = (char *)hdr;
        while (got < sizeof hdr) { ssize_t r = read(pipes[p], dst + got, sizeof hdr - got); if (r <= 0) break; got += (size_t)r; }
        if (got != sizeof hdr) { bad = 1; continue; }
        size_t want = (size_t)hdr[0] * sizeof(uint64_t); got = 0; dst = (char *)(all + total);
        while (got < want) { ssize_t r = read(pipes[p], dst + got, want - got); if (r <= 0) break; got += (size_t)r; }
        if (got != want) { bad = 1; continue; }
        total += (size_t)hdr[0]; failures += hdr[1]; close(pipes[p]);
    }
    for (int p = 0; p < c.pairs; p++) {
        int st; waitpid(pings[p], &st, 0); if (!WIFEXITED(st) || WEXITSTATUS(st)) bad = 1;
        waitpid(pongs[p], &st, 0);        if (!WIFEXITED(st) || WEXITSTATUS(st)) bad = 1;
    }
    ADS_Destroy(c.id);
    if (bad || total == 0) { fprintf(stderr, "benchmark failed: a participant exited abnormally\n"); return 1; }

    qsort(all, total, sizeof(uint64_t), cmp_u64);
    double sum = 0; for (size_t i = 0; i < total; i++) sum += (double)all[i];
    char cpu[128]; cpu_model(cpu, sizeof cpu);
    if (c.csv) {
        printf("pairs,rounds,payload,wait,cpus,min_ns,p50_ns,p90_ns,p99_ns,p999_ns,max_ns,mean_ns,failures\n");
        printf("%d,%zu,%d,%s,%ld,%llu,%llu,%llu,%llu,%llu,%llu,%.0f,%llu\n", c.pairs, total, c.payload, w, ncpu,
               (unsigned long long)all[0], (unsigned long long)pct(all, total, 50), (unsigned long long)pct(all, total, 90),
               (unsigned long long)pct(all, total, 99), (unsigned long long)pct(all, total, 99.9),
               (unsigned long long)all[total - 1], sum / (double)total, (unsigned long long)failures);
    } else {
        printf("ADS round trip: %d pair(s) = %d processes, payload %d B, wait=%s, %ld online CPU(s)\n", c.pairs, 2 * c.pairs, c.payload, w, ncpu);
        printf("  cpu: %s\n", cpu);
        printf("  samples %zu (warm-up %d/pair discarded), failures %llu\n", total, c.warmup, (unsigned long long)failures);
        printf("  min %8llu ns   p50 %8llu ns   p90 %8llu ns\n", (unsigned long long)all[0], (unsigned long long)pct(all, total, 50), (unsigned long long)pct(all, total, 90));
        printf("  p99 %8llu ns   p99.9 %6llu ns   max %8llu ns   mean %.0f ns\n", (unsigned long long)pct(all, total, 99),
               (unsigned long long)pct(all, total, 99.9), (unsigned long long)all[total - 1], sum / (double)total);
    }
    free(all);
    return failures ? 1 : 0;
}
