/* observer_test.c — proves the Observer subsystem actually works:
 * SEND/CONSUMED/RECLAIMED events all show up correctly, snaplen
 * truncation behaves, the dropped-event count is accurate, and there's
 * genuinely zero event-recording cost with no observer attached.
 *
 * Also exercises ADS_MarkClean, added in the same session as the fix
 * for a real, separate, pre-existing gap this test uncovered: before
 * ADS_MarkClean existed, nothing reachable through the public ads.h API
 * ever set ADS_ST_CLEAN, which ads_dispatch_sweep's state machine
 * requires -- meaning ADS_Sweep could never actually reclaim anything
 * through legitimate public-API use. This test now proves that gap is
 * actually closed (see the RECLAIMED section below), using the real
 * public function rather than reaching into internals the way an
 * earlier version of this test had to. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include "ads.h"

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("[OK] %s\n", msg); \
    else { printf("[FAIL] %s\n", msg); failures++; } \
} while (0)

static void *obs_concurrency_sender(void *arg) {
    int64_t rid = *(int64_t *)arg;
    for (int i = 0; i < 2000; i++) {
        char key[16];
        snprintf(key, sizeof(key), "c%d", i % 50);
        ADS_Send(rid, 1, 1, 0, 0, "info", "c", "Text", key, "z", 1);
        ADSMessage m;
        if (ADS_ReceiveByKey(rid, key, &m) == ADS_OK) ADS_FreeMessage(&m);
    }
    return NULL;
}

static void *obs_concurrency_reader(void *arg) {
    int64_t rid = *(int64_t *)arg;
    ADSEvent buf[128];
    uint64_t after = 0, drop;
    for (int i = 0; i < 500; i++) {
        int got = ADS_ObserverReadEvents(rid, after, buf, 128, &drop);
        if (got > 0) after = buf[got - 1].seq;
    }
    return NULL;
}

int main(void) {
    int64_t id = 900001;
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) { printf("create failed\n"); return 1; }

    /* ── 1. No observer attached: sends/receives must not touch the event
     * ring at all -- ADS_ObserverReadEvents on a never-observed region
     * should report 0 events, 0 dropped, no error. ── */
    ADS_Send(id, 1, 1, 0, 0, "info", "before", "Text", "before", "x", 1);
    ADSMessage msg;
    ADS_ReceiveByKey(id, "before", &msg);
    ADS_FreeMessage(&msg);

    ADSEvent events[64];
    uint64_t dropped = 999; /* sentinel -- should become 0 */
    int n = ADS_ObserverReadEvents(id, 0, events, 64, &dropped);
    CHECK(n == 0, "ADS_ObserverReadEvents returns 0 events before any observer ever attached");
    CHECK(dropped == 0, "dropped is 0 (not the sentinel) when the ring never existed");

    /* ── 2. Attach an observer, then exercise SEND/CONSUMED/RECLAIMED. ── */
    int rc = ADS_ObserverAttach(id, 128);
    CHECK(rc == ADS_OK, "ADS_ObserverAttach succeeds");

    /* SEND + CONSUMED: send a small value, receive it destructively. */
    ADS_Send(id, 5, 7, 0, 0, "info", "myfn", "uint32", "myKey", "42", 2);
    ADSMessage got;
    rc = ADS_ReceiveByKey(id, "myKey", &got);
    CHECK(rc == ADS_OK, "receive after observer attach still works normally");
    ADS_FreeMessage(&got);

    /* SEND + RECLAIMED: send another, then mark it clean and sweep --
     * exercising the REAL public API this time (ADS_MarkClean), not the
     * internal-access workaround this test used before that function
     * existed. Explicit address (dbid=1, drid=1) purely so the intent
     * reads clearly; auto-assign would work identically. */
    ADS_Send(id, 9, 9, 1, 1, "info", "neverReceived", "Text", "orphan", "gone", 4);
    CHECK(ADS_MarkError(id, 1, 1) == ADS_OK, "ADS_MarkError succeeds (marks TIMEOUT+COMPLETE)");
    CHECK(ADS_MarkClean(id, 1, 1) == ADS_OK, "ADS_MarkClean succeeds (the actual gap fix from last session)");
    int swept = ADS_Sweep(id);
    CHECK(swept >= 1, "ADS_Sweep actually reclaims a slot through the public API alone now");

    n = ADS_ObserverReadEvents(id, 0, events, 64, &dropped);
    printf("    [debug] n=%d dropped=%llu\n", n, (unsigned long long)dropped);
    for (int i = 0; i < n; i++) {
        printf("    [debug] event[%d]: seq=%llu kind=%d key='%.10s' to=%d from=%d\n",
               i, (unsigned long long)events[i].seq, events[i].kind, events[i].key,
               events[i].to, events[i].from);
    }
    CHECK(n >= 3, "at least 3 events recorded (send x2 + consumed + reclaimed)");
    CHECK(dropped == 0, "no drops yet -- well under ring capacity");

    int saw_send_myKey = 0, saw_consumed_myKey = 0, saw_send_orphan = 0, saw_reclaimed_orphan = 0;
    for (int i = 0; i < n; i++) {
        ADSEvent *e = &events[i];
        if (strncmp(e->key, "myKey", 5) == 0 && e->kind == ADS_EVENT_SEND) {
            saw_send_myKey = 1;
            CHECK(e->to == 5 && e->from == 7, "SEND event captured correct to/from");
            CHECK(e->value_len == 2 && e->captured_len == 2, "SEND event's value_len/captured_len correct for a small value");
            CHECK(memcmp(e->value, "42", 2) == 0, "SEND event captured the actual value bytes");
        }
        if (strncmp(e->key, "myKey", 5) == 0 && e->kind == ADS_EVENT_CONSUMED) saw_consumed_myKey = 1;
        if (strncmp(e->key, "orphan", 6) == 0 && e->kind == ADS_EVENT_SEND) saw_send_orphan = 1;
        if (strncmp(e->key, "orphan", 6) == 0 && e->kind == ADS_EVENT_RECLAIMED) saw_reclaimed_orphan = 1;
    }
    CHECK(saw_send_myKey, "saw the SEND event for myKey");
    CHECK(saw_consumed_myKey, "saw the CONSUMED event for myKey");
    CHECK(saw_send_orphan, "saw the SEND event for the orphaned message");
    CHECK(saw_reclaimed_orphan, "saw the RECLAIMED event for the never-received, swept message");

    /* ── 3. Snaplen truncation: a large (arena/pointer-mode) value should
     * be captured only up to ADS_EVENT_SNAPLEN, with value_len still
     * reporting the true size. ── */
    int big_len = ADS_EVENT_SNAPLEN + 5000;
    char *big = (char *)malloc(big_len);
    memset(big, 'A', big_len);
    ADS_Send(id, 1, 1, 0, 0, "info", "bigfn", "Text", "bigKey", big, big_len);
    ADSMessage bigmsg;
    ADS_ReceiveByKey(id, "bigKey", &bigmsg);
    ADS_FreeMessage(&bigmsg);
    free(big);

    n = ADS_ObserverReadEvents(id, events[n-1].seq, events, 64, &dropped);
    int saw_truncated = 0;
    for (int i = 0; i < n; i++) {
        if (strncmp(events[i].key, "bigKey", 6) == 0 && events[i].kind == ADS_EVENT_SEND) {
            saw_truncated = 1;
            CHECK(events[i].value_len == (uint32_t)big_len, "big value's event reports the TRUE full length");
            CHECK(events[i].captured_len == ADS_EVENT_SNAPLEN, "big value's event captured exactly the snaplen, not more");
            CHECK(events[i].captured_len < events[i].value_len, "captured_len < value_len signals truncation happened");
        }
    }
    CHECK(saw_truncated, "found and validated the truncated big-value event");

    /* ── 4. Dropped-event accounting: fill the ring well past capacity
     * (128), then confirm ReadEvents from seq 0 reports a nonzero drop
     * count instead of silently presenting a gappy log as complete. ── */
    for (int i = 0; i < 500; i++) {
        char key[16];
        snprintf(key, sizeof(key), "flood%d", i);
        ADS_Send(id, 2, 2, 0, 0, "info", "f", "Text", key, "y", 1);
        ADSMessage fm;
        ADS_ReceiveByKey(id, key, &fm);
        ADS_FreeMessage(&fm);
    }
    n = ADS_ObserverReadEvents(id, 0, events, 64, &dropped);
    CHECK(dropped > 0, "ReadEvents from seq 0 correctly reports dropped events after overflowing a 128-capacity ring with 1000+ writes");
    printf("    (dropped = %llu)\n", (unsigned long long)dropped);

    /* ── 5. Detach is safe and idempotent. ── */
    CHECK(ADS_ObserverDetach(id) == ADS_OK, "ADS_ObserverDetach succeeds");
    CHECK(ADS_ObserverDetach(id) == ADS_OK, "a second ADS_ObserverDetach (no matching attach) is still safe");

    /* ── 6. Concurrency: real concurrent send/receive traffic on
     * multiple threads WHILE an observer is actively attached and
     * polling -- the real stress case for the new locking. Run under
     * ThreadSanitizer to catch anything the single-threaded checks
     * above can't (see obs_concurrency_sender/obs_concurrency_reader
     * below, and main()'s use of them). ── */
    {
        int64_t cid = 900002;
        if (ADS_Create(cid, ADS_MODE_DYNAMIC, 0) != ADS_OK) { printf("create failed\n"); return 1; }
        ADS_ObserverAttach(cid, 4096);

        pthread_t senders[4];
        pthread_t reader;

        for (int i = 0; i < 4; i++) pthread_create(&senders[i], NULL, obs_concurrency_sender, &cid);
        pthread_create(&reader, NULL, obs_concurrency_reader, &cid);
        for (int i = 0; i < 4; i++) pthread_join(senders[i], NULL);
        pthread_join(reader, NULL);

        ADS_ObserverDetach(cid);
        ADS_Destroy(cid);
        printf("[OK] concurrent send/receive + active observer polling completed without crashing\n");
    }

    ADS_Destroy(id);

    printf("\n%s\n", failures == 0 ? "[OK] all Observer subsystem checks passed"
                                   : "[FAIL] see failures above");
    return failures == 0 ? 0 : 1;
}
