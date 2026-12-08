/* ready_list_test.c — proves the global ready-list fix for
 * ads_dispatch_receive_by_to's wildcard (to_filter < 0, "any recipient")
 * path: correctness under a mix of consumed/unconsumed/differently-`to`
 * messages, and that it's actually fast (O(1)-average) on a large,
 * nearly-full region rather than the O(65536) scan it used to be.
 *
 * Note up front: The JVM binding never actually calls this
 * wildcard form after an earlier fix made it always filter by its own
 * participant id instead -- so this path matters for ADS's public API
 * completeness and any OTHER caller that wants genuine "any recipient"
 * semantics, not for that binding's own performance. Worth testing regardless,
 * since it's still real, reachable public API surface.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "ads.h"

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("[OK] %s\n", msg); \
    else { printf("[FAIL] %s\n", msg); failures++; } \
} while (0)

static double now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(void) {
    int64_t id = 960001;
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) { printf("create failed\n"); return 1; }

    /* ── Correctness ── */

    /* Nothing sent yet: wildcard receive/peek must cleanly report empty,
     * not crash or return garbage. */
    ADSMessage m;
    CHECK(ADS_ReceiveByTo(id, -1, &m) == ADS_ERR_EMPTY, "wildcard receive on an empty region reports EMPTY");
    CHECK(ADS_PeekByTo(id, -1, &m) == ADS_ERR_EMPTY, "wildcard peek on an empty region reports EMPTY");

    /* Send to three different recipients; wildcard receive should be
     * able to find each of them (order isn't guaranteed -- see spec --
     * so just confirm we can drain all three via repeated wildcard
     * receives, and that a 4th comes back empty). */
    ADS_Send(id, 5, 1, 0, 0, "info", "a", "Text", "keyA", "1", 1);
    ADS_Send(id, 7, 1, 0, 0, "info", "b", "Text", "keyB", "2", 1);
    ADS_Send(id, 9, 1, 0, 0, "info", "c", "Text", "keyC", "3", 1);

    int seen_a = 0, seen_b = 0, seen_c = 0;
    for (int i = 0; i < 3; i++) {
        ADSMessage got;
        int rc = ADS_ReceiveByTo(id, -1, &got);
        if (rc != ADS_OK) { printf("[FAIL] expected 3 wildcard receives to succeed, one didn't (i=%d)\n", i); failures++; break; }
        if (strncmp(got.key, "keyA", 4) == 0) seen_a = 1;
        if (strncmp(got.key, "keyB", 4) == 0) seen_b = 1;
        if (strncmp(got.key, "keyC", 4) == 0) seen_c = 1;
        ADS_FreeMessage(&got);
    }
    CHECK(seen_a && seen_b && seen_c, "wildcard receive found all three differently-addressed messages");
    CHECK(ADS_ReceiveByTo(id, -1, &m) == ADS_ERR_EMPTY, "wildcard receive correctly empty after draining all three");

    /* Mix: consume one via a TARGETED to-filter, leave others, confirm
     * wildcard receive doesn't return the already-consumed one and the
     * ready list stays consistent (this specifically exercises
     * _reclaim's _ready_unlink alongside a targeted, not wildcard, path). */
    ADS_Send(id, 11, 1, 0, 0, "info", "d", "Text", "keyD", "4", 1);
    ADS_Send(id, 12, 1, 0, 0, "info", "e", "Text", "keyE", "5", 1);
    ADSMessage targeted;
    CHECK(ADS_ReceiveByTo(id, 11, &targeted) == ADS_OK, "targeted receive for to=11 succeeds");
    ADS_FreeMessage(&targeted);
    ADSMessage wild;
    CHECK(ADS_ReceiveByTo(id, -1, &wild) == ADS_OK, "wildcard receive still finds the remaining (to=12) message");
    CHECK(strncmp(wild.key, "keyE", 4) == 0, "wildcard receive found specifically the un-consumed one, not the already-reclaimed one");
    ADS_FreeMessage(&wild);
    CHECK(ADS_ReceiveByTo(id, -1, &m) == ADS_ERR_EMPTY, "wildcard receive correctly empty after both are gone");

    /* Peek (non-consuming): the message must still be there afterward. */
    ADS_Send(id, 20, 1, 0, 0, "info", "f", "Text", "keyF", "6", 1);
    ADSMessage peeked;
    CHECK(ADS_PeekByTo(id, -1, &peeked) == ADS_OK, "wildcard peek succeeds");
    ADS_FreeMessage(&peeked);
    ADSMessage stillThere;
    CHECK(ADS_ReceiveByTo(id, -1, &stillThere) == ADS_OK, "message is still there after a wildcard peek (non-destructive)");
    ADS_FreeMessage(&stillThere);

    ADS_Destroy(id);

    /* ── Performance: near-full region, wildcard receive should be fast
     * (O(1)-average via the ready list), not O(65536). ── */
    int64_t id2 = 960002;
    if (ADS_Create(id2, ADS_MODE_DYNAMIC, 0) != ADS_OK) { printf("create failed\n"); return 1; }
    int n = 65000;
    for (int i = 0; i < n; i++) {
        char key[16];
        snprintf(key, sizeof(key), "k%d", i);
        int rc = ADS_Send(id2, (uint8_t)(i % 256), 1, 0, 0, "v", "", "", key, "x", 1);
        if (rc < 0) { printf("send %d failed: %d\n", i, rc); break; }
    }
    /* Peek (non-consuming, repeatable) many times and time it. */
    int trials = 20000;
    double t0 = now_ms();
    for (int i = 0; i < trials; i++) {
        ADSMessage pm;
        if (ADS_PeekByTo(id2, -1, &pm) == ADS_OK) ADS_FreeMessage(&pm);
    }
    double t1 = now_ms();
    double per_call = (t1 - t0) / trials;
    printf("wildcard PeekByTo on a %d-message region: %.2fms total, %.5fms/call\n", n, t1 - t0, per_call);
    /* Generous threshold -- this isn't a precise micro-benchmark, just a
     * sanity check that it's genuinely fast (microseconds), not the
     * milliseconds/call an O(65536) scan showed in the by-key benchmark
     * from an earlier session. */
    CHECK(per_call < 0.05, "wildcard PeekByTo on a near-full region is fast (well under 0.05ms/call)");

    ADS_Destroy(id2);

    printf("\n%s\n", failures == 0 ? "[OK] all ready-list checks passed" : "[FAIL] see failures above");
    return failures == 0 ? 0 : 1;
}
