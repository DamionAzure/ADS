/* ══════════════════════════════════════════════════════════════════════════
 * ads_state_table.c — the State Table.
 *
 * Replaces the old 256x256 LUT-of-slot-indices with a 256x256 table of
 * 1-byte STATUS flags, one byte per DBID:DRID address. Because addresses
 * now map 1:1 to physical slots (no ring buffer), the byte at state[i] and
 * the record at slots[i] always describe the same address — there is no
 * indirection left to look up.
 *
 * Bit layout (matches the worked examples in spec.md exactly):
 *
 *   0000 0000  = 0x00  FREE               — completely free
 *   1000 0000  = 0x80  OCCUPIED           — occupied, clear of any states
 *   1100 0000  = 0xC0  OCCUPIED|COMPLETE  — occupied and complete
 *   1100 0100  = 0xC4  + PING             — occupied, complete, 1 ping
 *   1101 0100  = 0xD4  + PONG             — occupied, complete, pinged
 *                                            AND confirmed alive (removes
 *                                            the ambiguity of an
 *                                            unanswered ping)
 *   1100 0010  = 0xC2  + TIMEOUT          — occupied, complete, timeout
 *                                            (timeout always implies
 *                                            complete; error is the same
 *                                            bit as timeout)
 *   ...  ...1  = +CLEAN                   — "sweep me": reclaim to 0x00
 *                                            once truly done
 *
 * Bit 0x20 (ADS_ST_RESERVED_LOCK) is what Ping/Pong/MarkError/MarkClean
 * now actually use it for -- see ads_dispatch_ping et al. in
 * ads_dispatcher.c for the lock-free CAS scheme that upgrades those four
 * ops off the single region-wide spinlock. They never set that bit as a
 * literal lock flag on the byte (there's no separate "locked" state
 * value) -- they just atomically OR their own flag bit in via a
 * compare-exchange retry loop, gated on ADS_ST_OCCUPIED already being
 * set. That scheme only works if EVERY access to state[] anywhere in
 * this codebase goes through an atomic load/store (never a plain one) --
 * mixing atomic and non-atomic access to the same byte from different
 * threads is undefined behavior even where the hardware would tolerate
 * it, and would defeat the whole point of the CAS loop's compare step.
 * ads_st_get/ads_st_set below are RELAXED atomics, not full
 * acquire/release: everywhere they're called from inside an
 * ads_lock/ads_unlock section, that lock already supplies the ordering
 * this module's OTHER fields (slots[], the secondary indexes, the
 * counters) need; RELAXED here only has to guarantee state[] itself
 * isn't torn or UB-raced against the lock-free CAS paths, which it does.
 * Bit 0x08 (POINTER) is this implementation's own use of a reserved bit,
 * to mark "this slot's Value field is an arena reference, not inline
 * data" — see ads_internal.h / ADSValueRef. It's invisible to callers:
 * ADS_Receive/ADS_Peek resolve it transparently before returning.
 * ══════════════════════════════════════════════════════════════════════════
 */
#include <string.h>
#include "ads_internal.h"

uint8_t ads_st_get(ADSRegionHeader *h, uint8_t dbid, uint8_t drid) {
    return __atomic_load_n(&h->state[ads_addr_idx(dbid, drid)], __ATOMIC_RELAXED);
}

void ads_st_set(ADSRegionHeader *h, uint8_t dbid, uint8_t drid, uint8_t v) {
    __atomic_store_n(&h->state[ads_addr_idx(dbid, drid)], v, __ATOMIC_RELAXED);
}

int ads_st_is_free(uint8_t v) {
    return v == ADS_ST_FREE;
}
