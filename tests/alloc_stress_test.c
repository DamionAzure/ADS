/* alloc_stress_test.c -- randomized alloc/free churn with a content model:
 * every live block holds a unique fill; on free the fill is verified (catches
 * overlap and free-list header writes into live data). Also walks the free
 * list and reports fragmentation (free bytes, block count, largest block).
 * Intended to run under ASan+UBSan. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ads.h"
#include "../src/ads_internal.h"
static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("[FAIL] %s\n", m); fails++; } else printf("[OK] %s\n", m); } while (0)
#define SLOTS 2048
typedef struct { int64_t off; uint32_t len; unsigned char fill; } Blk;
static Blk live[SLOTS];
typedef struct { uint64_t size, next; } Hdr;

static void frag(ADSRegion *r, uint64_t *blocks, uint64_t *bytes, uint64_t *largest) {
    *blocks = *bytes = *largest = 0;
    for (uint64_t c = r->hdr->arena_free_head; c != UINT64_MAX; ) {
        Hdr *h = (Hdr *)((char *)ads_region_arena_ptr(r) + c);
        (*blocks)++; *bytes += h->size; if (h->size > *largest) *largest = h->size;
        if (*blocks > 10000000) break;                                   /* cycle guard */
        c = h->next;
    }
}
int main(void) {
    const int64_t id = 995021;
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) { puts("[FAIL] create"); return 1; }
    ADSRegion *r = ads_region_acquire(id);
    ads_lock(r->hdr);
    srand(99);
    int corrupt = 0, bad_align = 0, alloc_fail = 0; long ops = 0; uint64_t livebytes = 0, peaklive = 0;
    for (int i = 0; i < SLOTS; i++) live[i].off = -1;
    for (long it = 0; it < 300000; it++) {
        int s = rand() % SLOTS; Blk *b = &live[s];
        if (b->off >= 0) {
            unsigned char *p = (unsigned char *)ads_region_arena_ptr(r) + b->off;
            for (uint32_t k = 0; k < b->len; k++) if (p[k] != b->fill) { corrupt++; break; }
            ads_arena_free(r, (uint64_t)b->off, b->len); livebytes -= b->len; b->off = -1;
        } else {
            /* mix: tiny odd, medium, large odd; occasionally power-of-two edge sizes */
            int k = rand() % 10;
            uint32_t l = k < 4 ? 1 + rand() % 31 : k < 8 ? 32 + rand() % 600 : 600 + rand() % 5000;
            if (rand() % 7 == 0) l = (uint32_t)1 << (rand() % 12);
            if (rand() & 1) l |= 1;
            int64_t o = ads_arena_alloc(r, l);
            if (o < 0) { alloc_fail++; continue; }
            if (o % 8) bad_align++;
            b->off = o; b->len = l; b->fill = (unsigned char)(1 + (it % 250));
            memset((char *)ads_region_arena_ptr(r) + o, b->fill, l); livebytes += l; if (livebytes > peaklive) peaklive = livebytes;
        }
        ops++;
    }
    CHECK(bad_align == 0, "all offsets aligned across 300k mixed odd/even/power-of-two ops");
    CHECK(corrupt == 0, "no live block was overwritten (overlap or free-header write into live data)");
    CHECK(alloc_fail == 0, "no allocation failures on an unbounded DYNAMIC arena");
    uint64_t nb, fb, lg; frag(r, &nb, &fb, &lg);
    printf("[INFO] after churn: bump=%llu free_blocks=%llu free_bytes=%llu largest_free=%llu (%.1f%% of bump free)\n",
           (unsigned long long)r->hdr->arena_bump, (unsigned long long)nb, (unsigned long long)fb,
           (unsigned long long)lg, r->hdr->arena_bump ? 100.0 * fb / r->hdr->arena_bump : 0.0);
    printf("[INFO] peak live payload=%llu bytes; bump/peak = %.1fx\n", (unsigned long long)peaklive, (double)r->hdr->arena_bump / peaklive);
    CHECK(nb < 10000000, "free list is acyclic");
    /* drain everything: every block must come back to the list */
    for (int i = 0; i < SLOTS; i++) if (live[i].off >= 0) { ads_arena_free(r, (uint64_t)live[i].off, live[i].len); }
    frag(r, &nb, &fb, &lg);
    CHECK(fb <= r->hdr->arena_bump, "free bytes never exceed the high-water mark (no double-counting)");
    ads_unlock(r->hdr); ads_region_release(r); ADS_Destroy(id);
    return fails != 0;
}
