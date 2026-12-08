/* ══════════════════════════════════════════════════════════════════════════
 * ads_synchronizer.c — locking for a region.
 *
 * One spinlock per region, still deliberately simple -- but with a real
 * backoff strategy now, not a bare CAS loop. The original bare
 * test-and-set spin (retry the atomic RMW every single iteration) was
 * proven to cause severe unfairness under real contention: a stress test
 * with several threads doing tight-loop critical sections (RTP reserve/
 * release, reservation/attachment sweeps, sends) showed some threads
 * getting hundreds of iterations in 3 seconds while others got exactly
 * 1 -- not a deadlock, not a correctness bug (confirmed clean under
 * ThreadSanitizer), but a real fairness problem: a thread that just
 * released the lock (or one favored by cache-coherency timing) could
 * keep re-winning the race against other spinning threads indefinitely.
 *
 * Fixed with the standard "test, then test-and-set" pattern plus
 * exponential backoff: spin-READ the lock (a plain load generates no bus
 * traffic, unlike a locked CAS) until it looks free, THEN attempt the
 * actual atomic acquire, backing off (briefly busy-waiting, then
 * actually yielding the CPU once contention looks sustained) between
 * attempts instead of hammering the cache line every cycle. This is a
 * well-established technique, not a novel one -- still just a spinlock,
 * still region-scoped, same seam noted below for a future finer-grained
 * upgrade.
 * ══════════════════════════════════════════════════════════════════════════
 */
#include "ads_internal.h"

#if defined(_WIN32)
#include <windows.h>
void ads_lock(ADSRegionHeader *h) {
    int backoff = 1;
    for (;;) {
        if (InterlockedCompareExchange((volatile LONG *)&h->lock, 1, 0) == 0) return;
        while (__atomic_load_n((volatile LONG *)&h->lock, __ATOMIC_RELAXED) != 0) {
            for (int i = 0; i < backoff; i++) { /* busy-wait: cheap, no bus traffic */ }
            if (backoff < 1024) backoff *= 2;
            else SwitchToThread(); /* contention looks sustained -- actually yield */
        }
        backoff = 1; /* lock looked free -- reset backoff before retrying the real CAS */
    }
}
void ads_unlock(ADSRegionHeader *h) {
    InterlockedExchange((volatile LONG *)&h->lock, 0);
}
#else
#include <sched.h>
void ads_lock(ADSRegionHeader *h) {
    int backoff = 1;
    for (;;) {
        if (!__sync_lock_test_and_set(&h->lock, 1)) return;
        while (__atomic_load_n((volatile int32_t *)&h->lock, __ATOMIC_RELAXED) != 0) {
            for (int i = 0; i < backoff; i++) { /* busy-wait: cheap, no bus traffic */ }
            if (backoff < 1024) backoff *= 2;
            else sched_yield(); /* contention looks sustained -- actually yield */
        }
        backoff = 1; /* lock looked free -- reset backoff before retrying the real CAS */
    }
}
void ads_unlock(ADSRegionHeader *h) {
    __sync_lock_release(&h->lock);
}
#endif
