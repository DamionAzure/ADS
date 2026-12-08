/* corruption_defense_test.c — proves two hardening fixes in _copy_out/
 * _record_event: (1) a pointer-mode slot whose ADSValueRef magic doesn't
 * match is treated as corrupted and reported as an empty value instead
 * of blindly trusting a possibly-garbage offset/length, and (2) this
 * doesn't crash — reads back cleanly with value_len==0 rather than
 * segfaulting on an out-of-bounds arena read.
 *
 * Uses direct internal access (ads_internal.h) to simulate corruption
 * that can't actually be triggered through the public API (see
 * _copy_out's own comment on why: ADS always builds a valid ADSValueRef
 * itself, from its own ads_arena_alloc return value, never from raw
 * caller-supplied bytes) -- this is deliberately testing a defense-in-
 * depth measure against internal bugs/memory corruption, not something
 * externally reachable.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "ads.h"
#include "../src/ads_internal.h"

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("[OK] %s\n", msg); \
    else { printf("[FAIL] %s\n", msg); failures++; } \
} while (0)

int main(void) {
    int64_t id = 970001;
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) { printf("create failed\n"); return 1; }

    /* Send a real, large (pointer-mode) value normally first, to confirm
     * the happy path still works after these changes. */
    int big_len = 5000;
    char *big = (char *)malloc(big_len);
    memset(big, 'B', big_len);
    ADS_Send(id, 1, 1, 0, 0, "info", "f", "Text", "bigOk", big, big_len);
    free(big);
    ADSMessage got;
    CHECK(ADS_ReceiveByKey(id, "bigOk", &got) == ADS_OK, "normal pointer-mode receive still works");
    CHECK(got.value_len == (uint32_t)big_len, "normal pointer-mode value_len is correct");
    CHECK(got.value != NULL && ((char *)got.value)[0] == 'B', "normal pointer-mode value content is correct");
    ADS_FreeMessage(&got);

    /* Now send another large value, then directly corrupt its
     * ADSValueRef's magic field in-place before receiving it, via
     * internal access -- simulating the "something already went wrong
     * elsewhere" scenario the magic check defends against. */
    char *big2 = (char *)malloc(big_len);
    memset(big2, 'C', big_len);
    ADS_Send(id, 1, 1, 5, 5, "info", "f", "Text", "bigCorrupt", big2, big_len);
    free(big2);

    {
        ADSRegion *r = ads_region_acquire(id);
        ads_lock(r->hdr);
        ADSSlot *slot = &r->hdr->slots[ads_addr_idx(5, 5)];
        ADSValueRef ref;
        memcpy(&ref, slot->value, sizeof(ref));
        ref.magic = 0xDEADBEEF; /* deliberately wrong */
        memcpy(slot->value, &ref, sizeof(ref));
        ads_unlock(r->hdr);
        ads_region_release(r);
    }

    ADSMessage corrupt;
    int rc = ADS_ReceiveByKey(id, "bigCorrupt", &corrupt);
    CHECK(rc == ADS_OK, "receive of a magic-corrupted pointer-mode slot doesn't error out or crash");
    CHECK(corrupt.value_len == 0, "corrupted slot reports value_len==0 instead of trusting garbage length");
    CHECK(corrupt.value != NULL, "corrupted slot still returns a non-NULL value pointer (empty, not NULL)");
    ADS_FreeMessage(&corrupt);

    /* NULL value with a nonzero value_len used to hit undefined behavior
     * (a null-pointer memcpy source) specifically in the pointer-mode
     * branch (value_len large enough to not fit inline) -- the inline
     * branch already guarded against this, the pointer-mode one didn't.
     * Now rejected cleanly up front for both. */
    int32_t rc2 = ADS_Send(id, 1, 1, 0, 0, "info", "f", "Text", "nullVal", NULL, 5000);
    CHECK(rc2 == ADS_ERR_ARGS, "ADS_Send(NULL value, large value_len) is rejected cleanly, not UB");
    int32_t rc3 = ADS_Send(id, 1, 1, 0, 0, "info", "f", "Text", "nullValSmall", NULL, 10);
    CHECK(rc3 == ADS_ERR_ARGS, "same rejection for a small value_len too (both branches affected the same way)");
    int32_t rc4 = ADS_Send(id, 1, 1, 0, 0, "info", "f", "Text", "nullValZero", NULL, 0);
    CHECK(rc4 >= 0, "NULL value with value_len==0 is still fine (a legitimate empty value)");

    printf("(if this test's process is still running and printing output at all, the\n"
           " out-of-bounds arena read this check defends against did not happen --\n"
           " that failure mode is a segfault, not a normal [FAIL] line)\n");

    ADS_Destroy(id);

    printf("\n%s\n", failures == 0 ? "[OK] all corruption-defense checks passed" : "[FAIL] see failures above");
    return failures == 0 ? 0 : 1;
}
