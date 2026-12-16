/* ══════════════════════════════════════════════════════════════════════════
 * ads_allocator.c — the overflow arena allocator.
 *
 * A slot's Value field is 400 bytes. Anything bigger gets copied into this
 * region's arena instead, and the slot holds an ADSValueRef (magic/offset/
 * length) with ADS_ST_POINTER set on its state byte.
 *
 * The arena is a plain byte buffer (see ads_region.c for how it's mapped
 * and grown per ADSAllocMode). This module just carves it up:
 *   - bump-allocates from the high-water mark for new blocks
 *   - recycles freed blocks via a simple first-fit intrusive free list
 *     (each free block starts with a small header: {size, next_offset})
 *
 * This is intentionally simple, not a general-purpose malloc. Overflow
 * values are the exception path (most messages fit inline in 400 bytes);
 * this only has to be correct, not clever.
 *
 * ┌─────────────────────────────────────────────────────────────────────┐
 * │ DO NOT "OPTIMIZE" THE FREE-LIST SCAN BELOW WITHOUT AN ACTUAL REASON. │
 * └─────────────────────────────────────────────────────────────────────┘
 * ads_arena_alloc's free-list search is a plain O(n) first-fit linear
 * scan — a real, known, already-considered tradeoff, not an oversight.
 * A segregated/size-classed free list (or any other "make it O(1)"
 * redesign) was deliberately NOT done during a full ADS-core Big-O pass
 * (see HANDOFF.md) specifically BECAUSE:
 *   - this is the exception path, not the hot one — most messages fit
 *     inline in 400 bytes and never touch the arena at all;
 *   - this module's whole design philosophy, stated above, is
 *     "correct, not clever" — a segregated-fit rewrite is real,
 *     nontrivial new machinery (size classes, per-class buckets, a
 *     within-class fit strategy) for a benefit that only shows up under
 *     heavy overflow-value churn, which isn't the common case this was
 *     built for;
 *   - it would be the single largest, riskiest change available here,
 *     for a path that's rarely hot in practice — a bad effort/benefit
 *     trade next to everything else that same session actually fixed
 *     (real bugs, and Big-O work on paths that ARE always-hit
 *     regardless of traffic shape, like the ready-list/reservation-list
 *     indexing elsewhere in this project).
 * If you have an ACTUAL reason — a real workload that churns large
 * overflow values hard enough for this to show up in a profile, not
 * just "O(n) looks worse than O(1) in the abstract" — then touching this
 * is fair game. Read this whole comment block first, and make the
 * change with that specific reason written down, not as a drive-by
 * "cleanup." Absent a real reason: leave it alone.
 * ══════════════════════════════════════════════════════════════════════════
 */
#include <string.h>
#include "ads_internal.h"

typedef struct { uint64_t size; uint64_t next_offset; } FreeBlockHdr;
#define ADS_FREE_LIST_END UINT64_MAX

/* Every block is a multiple of the header's alignment, so every block start
 * (bump offsets are sums of block sizes from 0; the arena base is a page-
 * aligned mapping) can hold a FreeBlockHdr when it is freed. The same
 * rounding is applied in alloc and free so a block's size is consistent. */
#define ADS_ARENA_ALIGN ((uint64_t)_Alignof(FreeBlockHdr))
static inline uint64_t arena_block_size(uint32_t len) {
    uint64_t n = len < sizeof(FreeBlockHdr) ? sizeof(FreeBlockHdr) : len;
    return (n + ADS_ARENA_ALIGN - 1) & ~(ADS_ARENA_ALIGN - 1);   /* len <= 2^32, no overflow */
}

/* Returns a byte offset into the arena for a block of >= `len` bytes,
 * growing/committing the arena first if needed (subject to the region's
 * allocation mode / cap). Returns -1 on failure (arena full/at cap). */
/* NOTE: caller (ads_dispatcher.c) always holds the region lock already
 * (send/receive/reclaim are the only callers) — these two functions do
 * NOT lock internally. Calling them without the lock held is a bug. */
int64_t ads_arena_alloc(ADSRegion *r, uint32_t len) {
    ADSRegionHeader *h = r->hdr;
    uint64_t need = arena_block_size(len);

    /* First-fit scan of the free list — O(n) in the number of free
     * blocks, deliberately. See the file-level comment at the top of
     * this file before "fixing" this; it's not an oversight. */
    uint64_t prev = ADS_FREE_LIST_END, cur = h->arena_free_head;
    while (cur != ADS_FREE_LIST_END) {
        FreeBlockHdr *blk = (FreeBlockHdr *)((char *)ads_region_arena_ptr(r) + cur);
        if (blk->size >= need) {
            /* Unlink from the free list. */
            if (prev == ADS_FREE_LIST_END) h->arena_free_head = blk->next_offset;
            else {
                FreeBlockHdr *pblk = (FreeBlockHdr *)((char *)ads_region_arena_ptr(r) + prev);
                pblk->next_offset = blk->next_offset;
            }
            return (int64_t)cur;
        }
        prev = cur;
        cur = blk->next_offset;
    }

    /* No free block big enough — bump-allocate fresh space. */
    uint64_t offset = h->arena_bump;
    if (offset > UINT64_MAX - need) return -1;   /* offset + need would wrap */
    uint64_t new_bump = offset + need;

    if (h->arena_cap != 0 && new_bump > h->arena_cap) {
        return -1; /* would exceed the STATIC size or the AUTO ceiling */
    }
    if (ads_region_arena_ensure(r, new_bump) != 0) {
        return -1; /* DYNAMIC/AUTO growth failed (OS memory pressure etc.) */
    }
    h->arena_bump = new_bump;
    return (int64_t)offset;
}

void ads_arena_free(ADSRegion *r, uint64_t offset, uint32_t len) {
    ADSRegionHeader *h = r->hdr;
    uint64_t size = arena_block_size(len);

    FreeBlockHdr *blk = (FreeBlockHdr *)((char *)ads_region_arena_ptr(r) + offset);
    blk->size = size;
    blk->next_offset = h->arena_free_head;
    h->arena_free_head = offset;
}
