/* alloc_align_test.c -- every arena block must start at an offset aligned for
 * the free-list header (8 bytes), for ANY requested length; blocks must never
 * overlap; freed blocks must be reusable; and the public Send/Receive path
 * with odd-sized overflow values must round-trip. Run under UBSan to catch
 * the misaligned header write that ads_arena_free would otherwise do. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ads.h"
#include "../src/ads_internal.h"
static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("[FAIL] %s\n", m); fails++; } else printf("[OK] %s\n", m); } while (0)

#define N 4096
static int64_t off[N]; static uint32_t len[N];

int main(void) {
    const int64_t id = 995020;
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) { puts("[FAIL] create"); return 1; }
    ADSRegion *r = ads_region_acquire(id);
    ads_lock(r->hdr);

    /* 1. odd sizes: 1,17,401,... every returned offset 8-aligned. */
    int misaligned = 0, overlap = 0, n = 0;
    srand(7);
    for (; n < 2000; n++) {
        len[n] = (n < 64) ? (uint32_t)(n + 1) : (uint32_t)(1 + rand() % 3001);
        if (n % 3 == 0) len[n] |= 1;                       /* force odd */
        off[n] = ads_arena_alloc(r, len[n]);
        if (off[n] < 0) { printf("[FAIL] alloc failed at %d\n", n); fails++; break; }
        if (off[n] % _Alignof(uint64_t)) misaligned++;
        memset((char *)ads_region_arena_ptr(r) + off[n], (int)(n & 0xff), len[n]);
    }
    CHECK(misaligned == 0, "every fresh allocation offset is 8-byte aligned (odd lengths)");
    for (int i = 0; i < n; i++)                             /* contents intact => no overlap */
        for (uint32_t k = 0; k < len[i]; k++)
            if (((unsigned char *)ads_region_arena_ptr(r))[off[i] + k] != (unsigned char)(i & 0xff)) { overlap++; break; }
    CHECK(overlap == 0, "no two blocks overlap (each block kept its own fill)");

    /* 2. free every other block (headers get written at those offsets), churn. */
    for (int i = 0; i < n; i += 2) ads_arena_free(r, (uint64_t)off[i], len[i]);
    int reuse_bad = 0, reused = 0;
    for (int i = 0; i < n; i += 2) {
        uint32_t l = 1 + (uint32_t)(rand() % 40) * 2 + 1;   /* small odd, fits freed holes */
        int64_t o = ads_arena_alloc(r, l);
        if (o < 0) { reuse_bad++; continue; }
        if (o % _Alignof(uint64_t)) reuse_bad++;
        reused++;
        ads_arena_free(r, (uint64_t)o, l);
    }
    CHECK(reuse_bad == 0 && reused > 0, "alloc/free churn on odd sizes stays aligned and succeeds");

    /* 3. free list must not corrupt live neighbours */
    int damaged = 0;
    for (int i = 1; i < n; i += 2)
        for (uint32_t k = 0; k < len[i]; k++)
            if (((unsigned char *)ads_region_arena_ptr(r))[off[i] + k] != (unsigned char)(i & 0xff)) { damaged++; break; }
    CHECK(damaged == 0, "freeing neighbours never overwrote a live block");

    /* 4. bump overflow must fail cleanly, not wrap. */
    uint64_t save = r->hdr->arena_bump;
    r->hdr->arena_bump = UINT64_MAX - 4;
    int64_t o = ads_arena_alloc(r, 100000);   /* bigger than every free block => bump path */
    r->hdr->arena_bump = save;
    CHECK(o == -1, "offset+need overflow returns -1 instead of wrapping");

    ads_unlock(r->hdr);
    ads_region_release(r);

    /* 5. public path, odd-sized overflow payloads round-trip */
    int bad = 0;
    for (int i = 0; i < 300; i++) {
        uint32_t l = 401 + (uint32_t)(rand() % 2000) * 2 + (uint32_t)(i & 1);   /* mix odd/even */
        unsigned char *buf = malloc(l);
        memset(buf, 0x30 + (i & 15), l);
        int32_t a = ADS_Send(id, 1, 7, 0, 0, "v", "f", "t", "k", buf, l);
        ADSMessage m;
        if (a < 0 || ADS_Receive(id, (a >> 8) & 255, a & 255, &m) != ADS_OK) { bad++; free(buf); continue; }
        if (m.value_len != l || memcmp(m.value, buf, l)) bad++;
        ADS_FreeMessage(&m); free(buf);
    }
    CHECK(bad == 0, "300 odd/even overflow messages round-trip through Send/Receive");
    ADS_Destroy(id);
    return fails != 0;
}
