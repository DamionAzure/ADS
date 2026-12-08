/* reservation_index_test.c — proves the reserved-address index fix:
 * ads_dispatch_sweep_reservations now walks an O(k) chain instead of
 * always scanning all 65536 addresses, and behaves identically to
 * before for renewal vs fresh-claim vs release semantics.
 */
#include <stdio.h>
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
    int64_t id = 990001;
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) { printf("create failed\n"); return 1; }

    /* Correctness: reserve a small range, confirm ownership, release it,
     * confirm it's gone. */
    CHECK(ADS_ReserveRange(id, 3, 0, 9, 42) == ADS_OK, "reserve a 10-address range for owner 42");
    int16_t owner;
    ADS_GetOwner(id, 3, 5, &owner);
    CHECK(owner == 42, "an address in the reserved range reports the right owner");
    CHECK(ADS_ReserveRange(id, 3, 0, 4, 42) == ADS_OK, "renewing part of the same owner's range succeeds");
    CHECK(ADS_ReserveRange(id, 3, 5, 9, 99) == ADS_ERR_ALREADY_EXISTS,
          "a DIFFERENT owner can't claim part of an already-reserved range");
    CHECK(ADS_ReleaseRange(id, 3, 0, 9, 42) == ADS_OK, "release the range");
    ADS_GetOwner(id, 3, 5, &owner);
    CHECK(owner == -1, "the address is unowned again after release");

    /* Sweep correctness: reserve, force expiry via timeout_ns=0, confirm
     * it's swept; reserve again and confirm a live one survives a sweep
     * with a long timeout. */
    ADS_ReserveRange(id, 4, 0, 0, 7);
    int swept = ADS_SweepReservations(id, 0); /* 0 == immediately eligible */
    CHECK(swept >= 1, "an expired reservation is actually swept");
    ADS_GetOwner(id, 4, 0, &owner);
    CHECK(owner == -1, "swept address is unowned afterward");

    ADS_ReserveRange(id, 4, 1, 1, 7);
    int swept2 = ADS_SweepReservations(id, 999999999999ULL); /* effectively never expires */
    ADS_GetOwner(id, 4, 1, &owner);
    CHECK(owner == 7, "a fresh reservation survives a sweep with a long timeout");

    /* Performance: reserve a LOT of small ranges scattered across many
     * dbids (simulating realistic sparse RTP usage -- a handful of
     * dedicated ranges, not most of the address space), then time
     * repeated sweeps. Should be fast (proportional to how many are
     * actually reserved, not always 65536). */
    int n = 2000;
    for (int i = 0; i < n; i++) {
        uint8_t dbid = (uint8_t)(10 + (i % 200));
        uint8_t drid = (uint8_t)(i % 256);
        ADS_ReserveRange(id, dbid, drid, drid, (uint8_t)(i % 250));
    }
    int trials = 5000;
    double t0 = now_ms();
    for (int i = 0; i < trials; i++) {
        ADS_SweepReservations(id, 999999999999ULL); /* nothing expires -- pure walk cost */
    }
    double t1 = now_ms();
    double per_call = (t1 - t0) / trials;
    printf("SweepReservations over %d reservations, %d calls: %.2fms total, %.5fms/call\n",
           n, trials, t1 - t0, per_call);
    CHECK(per_call < 0.05, "SweepReservations with ~2000 reservations is fast (well under 0.05ms/call)");

    ADS_Destroy(id);

    printf("\n%s\n", failures == 0 ? "[OK] all reservation-index checks passed" : "[FAIL] see failures above");
    return failures == 0 ? 0 : 1;
}
