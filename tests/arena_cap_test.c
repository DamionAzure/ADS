/* arena_cap_test.c — proves ads_region_arena_ensure's fix: a DYNAMIC-mode
 * region (arena_cap==0, i.e. "no user-requested cap") must still refuse
 * to grow past the arena's actual hard ceiling (the original mmap
 * reservation size), instead of silently reporting success for a size
 * that would later segfault on write. Requests an absurd size (1TB) that
 * exceeds any platform's real ceiling (256MB on Windows, 16GB on POSIX)
 * without needing to know the exact constant.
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
    int64_t id = 980001;
    /* MODE_DYNAMIC specifically -- arena_cap==0, the exact case the bug
     * affected (a mode WITH an explicit cap already clamped correctly
     * before this fix). */
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) { printf("create failed\n"); return 1; }

    ADSRegion *r = ads_region_acquire(id);
    CHECK(r != NULL, "region acquired for internal testing");
    CHECK(r->hdr->arena_cap == 0, "confirms DYNAMIC mode really does have arena_cap==0 (the exact case this bug needed)");

    /* The actual test: ask for something no real machine's arena
     * reservation could ever satisfy. Before the fix, this returned
     * success (target grew unbounded since arena_cap==0 skipped the old
     * clamp) -- correct behavior is a clean failure here instead. */
    uint64_t absurd = (uint64_t)1 * 1024 * 1024 * 1024 * 1024; /* 1TB */
    int rc = ads_region_arena_ensure(r, absurd);
    CHECK(rc != 0, "requesting 1TB on a DYNAMIC-mode region is cleanly rejected, not silently accepted");

    /* Confirm the region is still perfectly usable afterward -- a
     * rejected oversized request shouldn't leave anything corrupted. */
    ADS_Send(id, 1, 1, 0, 0, "info", "x", "Text", "stillWorks", "y", 1);
    ADSMessage m;
    CHECK(ADS_ReceiveByKey(id, "stillWorks", &m) == ADS_OK,
          "region still works normally after the oversized request was rejected");
    ADS_FreeMessage(&m);

    /* A reasonably large but legitimate value should still work fine. */
    int ok_len = 100000; /* 100KB -- comfortably real, comfortably overflow-mode */
    char *buf = (char *)malloc(ok_len);
    memset(buf, 'Z', ok_len);
    int src = ADS_Send(id, 1, 1, 0, 0, "info", "y", "Text", "reasonableSize", buf, ok_len);
    free(buf);
    CHECK(src >= 0, "a reasonably-sized (100KB) overflow value still sends fine");
    ADSMessage m2;
    CHECK(ADS_ReceiveByKey(id, "reasonableSize", &m2) == ADS_OK && m2.value_len == (uint32_t)ok_len,
          "and receives back correctly, with the right length");
    ADS_FreeMessage(&m2);

    ads_region_release(r);
    ADS_Destroy(id);

    printf("\n%s\n", failures == 0 ? "[OK] all arena-cap checks passed" : "[FAIL] see failures above");
    return failures == 0 ? 0 : 1;
}
