/* ══════════════════════════════════════════════════════════════════════════
 * ads_dispatcher.c — the Dispatcher.
 *
 * Everything that decides WHERE a message goes and WHICH message a receive
 * call gets back lives here. The State Table module only knows how to
 * read/write a status byte; this module is what gives those bytes meaning
 * (occupied -> complete -> [ping|timeout] -> clean -> free).
 * ══════════════════════════════════════════════════════════════════════════
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "ads_internal.h"

/* ── helpers ──────────────────────────────────────────────────────────── */

/* Records one Observer event, if (and only if) at least one observer is
 * currently attached to this region. See ads.h's Observer subsystem doc
 * comment for the full design rationale -- in short: fixed-size event
 * records, a bounded snaplen for the value instead of an unconditional
 * full copy, and near-zero cost (one integer compare) when
 * observer_count is 0.
 *
 * Called from every place a slot's occupancy actually changes in a way
 * worth observing: a successful Send, a successful consuming Receive
 * (by address/key/to), and a sweep reclaiming a slot that was never
 * consumed. Always called from within the caller's existing ads_lock/
 * ads_unlock section -- this does not take its own lock, and must not
 * (the ring buffer write below assumes the region-wide lock already
 * serializes it against every other writer, the same guarantee
 * _key_link/_to_link etc. already rely on). */
static void _record_event(ADSRegion *r, uint8_t kind, const ADSSlot *slot, uint8_t st) {
    ADSRegionHeader *h = r->hdr;
    if (h->observer_count == 0) return; /* the only cost when nobody's observing */

    if (!r->events) {
        /* This process has never mapped the event ring before -- either
         * because it's about to record its very first event, or because
         * ANOTHER process turned observation on after this process had
         * already been attached to the region for a while (so its
         * process-local r->events is still NULL even though
         * h->observer_count/event_ring_capacity are now nonzero). Map it
         * now, lazily. capacity_hint is ignored here (0) since if we've
         * reached this point the ring either already exists (normal
         * case) or observer_count>0 implies ADS_ObserverAttach already
         * set event_ring_capacity -- see ads_region_ensure_events. */
        if (ads_region_ensure_events(r, 0) != ADS_OK) return; /* couldn't
            map it -- drop this one event rather than fail the Send/
            Receive call that's actually the point of this operation */
    }

    ADSEvent *ring = (ADSEvent *)r->events;
    uint64_t seq = h->event_write_seq++;
    ADSEvent *ev = &ring[seq % h->event_ring_capacity];

    ev->seq   = seq;
    ev->ts_ns = (int64_t)ads_now_ns();
    ev->kind  = kind;
    ev->to = slot->to; ev->from = slot->from; ev->dbid = slot->dbid; ev->drid = slot->drid;
    memcpy(ev->verb, slot->verb, sizeof(ev->verb));
    memcpy(ev->fn,   slot->fn,   sizeof(ev->fn));
    memcpy(ev->type, slot->type, sizeof(ev->type));
    memcpy(ev->key,  slot->key,  sizeof(ev->key));

    /* send_seq correlation (see ads.h's doc comment on ADSEvent.send_seq
     * for why this exists at all -- short version: address/key/fn are
     * routinely reused message-to-message, so a consumer trying to pair
     * a CONSUMED event back to "the" matching SEND by anything other
     * than an explicit id is inherently ambiguous under fast, repetitive
     * traffic). h->last_send_seq[] is per-address bookkeeping, indexed
     * the same way h->slots[]/h->state[] already are -- NOT part of the
     * 512-byte ADSSlot wire format, purely internal, like timestamp_ns.
     *
     * Only touched here, inside the observer_count>0 branch that already
     * gates this entire function -- recording send_seq costs nothing on
     * the hot Send/Receive path when nobody's observing, same guarantee
     * the rest of this function already makes for the event-ring write
     * itself. The one honest limitation this leaves: if an observer
     * ATTACHES in the gap between an unobserved SEND and its later
     * CONSUMED/RECLAIMED (so the SEND was never recorded here, but the
     * consume now is), last_send_seq[] for that address could still hold
     * a STALE value from a much earlier, unrelated occupant rather than
     * ADS_EVENT_SEND_SEQ_UNKNOWN -- a narrow, second-order edge case
     * (mid-flight attach racing a specific address's own send/consume
     * pair) judged not worth an unconditional per-send write on every
     * Send call, observed or not, to fully close. Known and accepted,
     * not silently ignored -- see CHANGELOG. */
    int addr_idx = ads_addr_idx(slot->dbid, slot->drid);
    if (kind == ADS_EVENT_SEND) {
        ev->send_seq = seq; /* self-reference */
        h->last_send_seq[addr_idx] = seq;
    } else {
        ev->send_seq = h->last_send_seq[addr_idx];
    }

    uint32_t full_len;
    const uint8_t *value_ptr;
    ADSValueRef ref;
    static const uint8_t EMPTY_BYTE = 0;
    if (st & ADS_ST_POINTER) {
        memcpy(&ref, slot->value, sizeof(ref));
        if (ref.magic != ADS_PTR_MAGIC) {
            /* Same defensive check and same reasoning as _copy_out's --
             * internal-corruption defense, not an externally reachable
             * gap (see that function's comment for the full story).
             * Report an empty value rather than trust an offset/length
             * that might not mean anything. */
            full_len = 0;
            value_ptr = &EMPTY_BYTE;
        } else {
            full_len  = (uint32_t)ref.length;
            value_ptr = (const uint8_t *)ads_region_arena_ptr(r) + ref.offset;
        }
    } else {
        full_len  = slot->value_len;
        value_ptr = (const uint8_t *)slot->value;
    }

    ev->value_len = full_len;
    uint32_t cap_len = full_len < ADS_EVENT_SNAPLEN ? full_len : ADS_EVENT_SNAPLEN;
    if (cap_len) memcpy(ev->value, value_ptr, cap_len);
    ev->captured_len = cap_len;
}

static void _copy_out(ADSRegion *r, ADSSlot *slot, ADSMessage *out) {
    out->to = slot->to; out->from = slot->from;
    out->dbid = slot->dbid; out->drid = slot->drid;
    memcpy(out->verb, slot->verb, ADS_VERB_MAX);
    memcpy(out->fn,   slot->fn,   ADS_FN_MAX);
    memcpy(out->type, slot->type, ADS_TYPE_MAX);
    memcpy(out->key,  slot->key,  ADS_KEY_MAX);

    uint8_t st = ads_st_get(r->hdr, slot->dbid, slot->drid);
    if (st & ADS_ST_POINTER) {
        ADSValueRef ref;
        memcpy(&ref, slot->value, sizeof(ref));
        /* ref.magic is written by ads_dispatch_send every time it builds
         * a pointer-mode ADSValueRef (see that function) and was never
         * actually checked anywhere before this -- despite its own field
         * comment calling it a "sanity check". Not an externally
         * exploitable gap (a caller can't inject an arbitrary
         * ADSValueRef through the public Send API; ADS always
         * constructs this struct itself, from its own ads_arena_alloc
         * return value and the caller's own length, never from raw wire
         * bytes) but real defense against an internal bug or memory
         * corruption elsewhere confusing this slot's actual layout --
         * without this check, a mismatch would silently read
         * ref.offset/ref.length as if they were trustworthy and could
         * walk arbitrarily far outside the arena's actual mapped size. */
        if (ref.magic != ADS_PTR_MAGIC) {
            out->value_len = 0;
            out->value = malloc(1);
            if (out->value) ((char *)out->value)[0] = '\0';
            return;
        }
        out->value_len = ref.length;
        out->value = malloc(ref.length ? (size_t)ref.length : 1);
        if (!out->value) {
            /* Allocation failure -- a large legitimate value under real
             * memory pressure, not necessarily corruption. Previously
             * this fell straight through to memcpy with out->value still
             * NULL: undefined behavior (a null-pointer write), not a
             * clean failure. Fail safe instead: report empty rather than
             * crash. A caller that actually needed those bytes will
             * still notice value_len==0 doesn't match what it expected,
             * which is a far better failure mode than a crash. */
            out->value_len = 0;
            return;
        }
        memcpy(out->value, (char *)ads_region_arena_ptr(r) + ref.offset, ref.length);
    } else {
        /* Real length, exactly as sent -- ads_dispatch_send wrote this
         * explicitly. No more strnlen: a payload with an embedded NUL
         * byte (completely normal for actual binary "bytes", not just
         * text) now comes back at its true length instead of truncated
         * at the first zero. We still null-terminate the malloc'd buffer
         * one byte past the real length purely as a courtesy for callers
         * who know they sent a C string and want to treat it like one
         * with %s/strlen -- that extra byte is never counted in
         * value_len and never part of what was actually sent. */
        uint32_t n = slot->value_len;
        out->value = malloc((size_t)n + 1);
        if (!out->value) { out->value_len = 0; return; } /* same fail-safe as above -- was an unchecked malloc before this */
        out->value_len = n;
        memcpy(out->value, slot->value, n);
        ((char *)out->value)[n] = '\0';
    }
}

/* ── Per-slot lock-free flag ops (the "future per-slot lock upgrade" bit5
 * comment in ads_internal.h/ads.h finally gets used) ────────────────────
 *
 * Ping, Pong, MarkError, and MarkClean all share one shape: "if this
 * address is OCCUPIED, OR one specific flag bit into its state byte."
 * None of them touch slots[], timestamp_ns[], the secondary indexes
 * (key/to/ready/reserved chains), or any of the region-wide counters --
 * they read and write exactly one byte, state[idx], and nothing else.
 * That means they don't actually need the region-wide lock at all: the
 * ONLY thing that could race with one of them on the SAME address is
 * something else writing state[idx], and every other writer (Send,
 * _reclaim, ads_dispatch_check_timeouts) only ever transitions an
 * address into or out of OCCUPIED while already holding the region lock
 * -- so a compare-exchange retry loop here, gated on OCCUPIED still
 * being set, either succeeds cleanly or (if the address got reclaimed or
 * freshly re-sent to concurrently) fails its compare and re-reads,
 * correctly discovering OCCUPIED is no longer set and backing out with
 * ADS_ERR_INVALID_ADDR -- exactly the same answer a lock-held check
 * would have given, just without ever taking the lock.
 *
 * This is a real reduction in contention for exactly these four ops
 * (previously fully serialized against every Send/Receive/Reserve/Sweep
 * in the region, now serialized against nothing but each other on the
 * SAME address) but it does NOT change how Send/Receive/Reserve/Sweep
 * themselves are synchronized -- those still go through the single
 * region-wide lock, because they also touch the secondary indexes and
 * counters, which this scheme deliberately doesn't try to shard (see the
 * ADS_AUDIT.md discussion of why that's a much bigger redesign). */
static int _st_set_bit_if_occupied(ADSRegionHeader *h, int idx, uint8_t bit) {
    uint8_t cur = __atomic_load_n(&h->state[idx], __ATOMIC_RELAXED);
    for (;;) {
        if (!(cur & ADS_ST_OCCUPIED)) return 0; /* never writes to a
            non-occupied address at all -- nothing to back out of */
        uint8_t desired = (uint8_t)(cur | bit);
        if (desired == cur) return 1; /* already set -- idempotent, no CAS needed */
        if (__atomic_compare_exchange_n(&h->state[idx], &cur, desired,
                                         /*weak=*/1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return 1;
        }
        /* compare_exchange refreshed `cur` to the current value on
         * failure -- loop re-checks OCCUPIED against that fresh read,
         * not the stale one, so this can never lose a concurrent
         * update from another lock-free caller on this same address. */
    }
}

/* ── secondary index maintenance ─────────────────────────────────────── */

static void _key_link(ADSRegionHeader *h, int idx) {
    int32_t bucket = (int32_t)(ads_key_hash(h->slots[idx].key) & (ADS_KEY_HASH_BUCKETS - 1));
    int32_t old_head = h->key_bucket_head[bucket];
    h->key_chain_prev[idx] = -1;
    h->key_chain_next[idx] = old_head;
    if (old_head >= 0) h->key_chain_prev[old_head] = idx;
    h->key_bucket_head[bucket] = idx;
}

static void _key_unlink(ADSRegionHeader *h, int idx) {
    int32_t bucket = (int32_t)(ads_key_hash(h->slots[idx].key) & (ADS_KEY_HASH_BUCKETS - 1));
    int32_t prev = h->key_chain_prev[idx], next = h->key_chain_next[idx];
    if (prev >= 0) h->key_chain_next[prev] = next; else h->key_bucket_head[bucket] = next;
    if (next >= 0) h->key_chain_prev[next] = prev;
    h->key_chain_prev[idx] = h->key_chain_next[idx] = -1;
}

static void _to_link(ADSRegionHeader *h, int idx) {
    uint8_t bucket = h->slots[idx].to;
    int32_t old_head = h->to_bucket_head[bucket];
    h->to_chain_prev[idx] = -1;
    h->to_chain_next[idx] = old_head;
    if (old_head >= 0) h->to_chain_prev[old_head] = idx;
    h->to_bucket_head[bucket] = idx;
}

static void _to_unlink(ADSRegionHeader *h, int idx) {
    uint8_t bucket = h->slots[idx].to;
    int32_t prev = h->to_chain_prev[idx], next = h->to_chain_next[idx];
    if (prev >= 0) h->to_chain_next[prev] = next; else h->to_bucket_head[bucket] = next;
    if (next >= 0) h->to_chain_prev[next] = prev;
    h->to_chain_prev[idx] = h->to_chain_next[idx] = -1;
}

/* Same shape as _to_link/_to_unlink just above, bucketed by dbid instead
 * of `to` -- this is the free-address index, see its doc comment on
 * free_bucket_head in ads_internal.h for what it's for. Called on the
 * opposite transitions from _key_link/_to_link/_ready_link though:
 * those link an address IN when it becomes occupied+ready; this links an
 * address IN when it becomes free (i.e. at the same point _reclaim
 * already flips dbid_free_count/free_total upward), and unlinks when an
 * address is claimed (the same point those counters go down). */
static void _free_link(ADSRegionHeader *h, int idx, uint8_t dbid) {
    int32_t old_head = h->free_bucket_head[dbid];
    h->free_chain_prev[idx] = -1;
    h->free_chain_next[idx] = old_head;
    if (old_head >= 0) h->free_chain_prev[old_head] = idx;
    h->free_bucket_head[dbid] = idx;
}

static void _free_unlink(ADSRegionHeader *h, int idx, uint8_t dbid) {
    int32_t prev = h->free_chain_prev[idx], next = h->free_chain_next[idx];
    if (prev >= 0) h->free_chain_next[prev] = next; else h->free_bucket_head[dbid] = next;
    if (next >= 0) h->free_chain_prev[next] = prev;
    h->free_chain_prev[idx] = h->free_chain_next[idx] = -1;
}

/* Builds the initial free chain for every DBID on a freshly-created
 * region, where all 65536 addresses start free. Linked 255 down to 0 so
 * that repeated head-insertion leaves drid 0 at the head of each chain
 * -- i.e. a fresh region's first-ever auto-assigned fill still pops
 * ascending (0, 1, 2, ...), matching the old scan's behavior, even
 * though later reclaim/re-link during normal running is LIFO (see
 * free_bucket_head's doc comment on that). One-time O(65536) cost at
 * region creation, never on the hot path. */
void ads_dispatch_free_list_init(ADSRegionHeader *h) {
    for (int d = 0; d < ADS_DIM; d++) h->free_bucket_head[d] = -1;
    for (int d = 0; d < ADS_DIM; d++) {
        for (int drid = ADS_DIM - 1; drid >= 0; drid--) {
            _free_link(h, ads_addr_idx((uint8_t)d, (uint8_t)drid), (uint8_t)d);
        }
    }
}

/* Single global chain, not bucketed by anything -- this is what answers
 * "any occupied+complete address, regardless of recipient" in O(1)
 * average instead of an O(65536) scan. See ads_internal.h's doc comment
 * above ready_head for the full rationale and the one wrinkle (link only
 * once a slot is genuinely ready, from wherever that happens to become
 * true) that key/to's link functions don't need to worry about. */
static void _ready_link(ADSRegionHeader *h, int idx) {
    int32_t old_head = h->ready_head;
    h->ready_chain_prev[idx] = -1;
    h->ready_chain_next[idx] = old_head;
    if (old_head >= 0) h->ready_chain_prev[old_head] = idx;
    h->ready_head = idx;
}

static void _ready_unlink(ADSRegionHeader *h, int idx) {
    int32_t prev = h->ready_chain_prev[idx], next = h->ready_chain_next[idx];
    if (prev >= 0) h->ready_chain_next[prev] = next; else h->ready_head = next;
    if (next >= 0) h->ready_chain_prev[next] = prev;
    h->ready_chain_prev[idx] = h->ready_chain_next[idx] = -1;
}

/* Same shape as _ready_link/_ready_unlink, for RTP reservations instead
 * of message slots -- see ads_internal.h's doc comment above
 * reserved_head for the full rationale. */
static void _reserved_link(ADSRegionHeader *h, int idx) {
    int32_t old_head = h->reserved_head;
    h->reserved_chain_prev[idx] = -1;
    h->reserved_chain_next[idx] = old_head;
    if (old_head >= 0) h->reserved_chain_prev[old_head] = idx;
    h->reserved_head = idx;
}

static void _reserved_unlink(ADSRegionHeader *h, int idx) {
    int32_t prev = h->reserved_chain_prev[idx], next = h->reserved_chain_next[idx];
    if (prev >= 0) h->reserved_chain_next[prev] = next; else h->reserved_head = next;
    if (next >= 0) h->reserved_chain_prev[next] = prev;
    h->reserved_chain_prev[idx] = h->reserved_chain_next[idx] = -1;
}

ADS_API void ADS_CALL ADS_FreeMessage(ADSMessage *msg) {
    if (msg && msg->value) { free(msg->value); msg->value = NULL; msg->value_len = 0; }
}

/* ── Send ─────────────────────────────────────────────────────────────── */

int32_t ads_dispatch_send(ADSRegion *r, uint8_t to, uint8_t from, uint8_t dbid, uint8_t drid,
                           const char *verb, const char *fn, const char *type, const char *key,
                           const void *value, uint32_t value_len) {
    /* NULL value with a nonzero value_len is a nonsensical, invalid
     * combination -- checked once, up front, before taking the lock at
     * all (a pure argument-shape check needs no synchronization).
     * Previously the inline-value branch below guarded against this
     * (`if (value && value_len) memcpy(...)`) but the POINTER-mode
     * branch (value_len > ADS_VALUE_MAX) did not: it called
     * memcpy(dest, value, value_len) unconditionally, so a caller
     * passing NULL with a large value_len hit undefined behavior (a
     * null-pointer read) instead of a clean, immediate error. Rejecting
     * this shape once here, before either branch, closes it for both. */
    if (!value && value_len > 0) return ADS_ERR_ARGS;

    ADSRegionHeader *h = r->hdr;
    ads_lock(h);

    int explicit_addr = (dbid != 0 || drid != 0);

    if (explicit_addr) {
        if (!ads_st_is_free(ads_st_get(h, dbid, drid))) {
            ads_unlock(h);
            return ADS_ERR_INVALID_ADDR; /* address occupied */
        }
    } else {
        /* Auto-assign: reuse the current batch if this send arrives
         * inside the batching window, else roll to a fresh DBID — same
         * policy as before, just walked against the State Table now
         * instead of a LUT, and 000:000 is a legitimate address so the
         * walk no longer has to skip row/col 0. */
        if (h->free_total == 0) {
            ads_unlock(h);
            return ADS_ERR_FULL; /* O(1) rejection, no scan needed at all */
        }

        uint64_t now = ads_now_ns();
        #define ADS_BATCH_WINDOW_NS 100000ULL
        int fresh_batch = (now - h->last_send_ns > ADS_BATCH_WINDOW_NS);
        if (fresh_batch) {
            h->auto_drid = 0;
            h->auto_dbid = (uint8_t)(h->auto_dbid + 1); /* actually roll to a fresh dbid --
                previously this line was missing, so every separately-timed
                auto-assigned send kept landing in the SAME dbid (only drid
                was reset), which is the opposite of what "fresh batch"
                means. Confirmed by testing: 5 sends spaced 200us apart
                (well outside the 100us window) all landed at dbid 0
                before this fix. */
        } else {
            h->auto_drid = (uint8_t)(h->auto_drid + 1);
            if (h->auto_drid == 0) h->auto_dbid = (uint8_t)(h->auto_dbid + 1);
        }

        /* DBID-level O(256) worst case to find a DBID with room (O(1) per
         * skip, unchanged from before) + a free_bucket_head chain pop
         * within whichever DBID is actually found to have room -- no
         * inner 256-step scan anymore. Every node on that DBID's free
         * chain is genuinely free by construction (kept in sync at the
         * exact two places occupancy changes -- see free_bucket_head's
         * doc comment in ads_internal.h), so ads_st_is_free doesn't even
         * need re-checking here the way the old address-by-address scan
         * did; the only thing that can still disqualify a chain node is
         * an RTP reservation to someone else, which isn't reflected in
         * the chain at all (reservation is a separate axis from
         * occupancy) -- so that's still checked per-candidate, just
         * against however many chain nodes are actually reserved-away
         * rather than against up to 256 addresses regardless. We already
         * know (free_total > 0, checked above) a free address exists
         * somewhere, so the outer loop is guaranteed to terminate. */
        uint8_t dbid_cursor = h->auto_dbid;
        int found = 0;
        for (int dcount = 0; dcount < ADS_DIM && !found; dcount++, dbid_cursor++) {
            if (h->dbid_free_count[dbid_cursor] == 0) continue; /* O(1) skip */
            for (int32_t node = h->free_bucket_head[dbid_cursor]; node >= 0;
                 node = h->free_chain_next[node]) {
                int16_t owner = h->addr_owner[node];
                if (owner != -1 && owner != (int16_t)from) continue; /* RTP:
                    reserved to a different participant -- auto-assign steers
                    around it. Explicit Send is NOT affected by this at all;
                    see ADS_ReserveRange's doc in ads.h for why. */
                h->auto_dbid = dbid_cursor;
                h->auto_drid = (uint8_t)(node - (int32_t)dbid_cursor * ADS_DIM);
                found = 1;
                break;
            }
        }
        if (!found) { ads_unlock(h); return ADS_ERR_FULL; } /* every free
            address in every non-empty DBID happened to be reserved to
            someone else -- rare (reservations are deliberate, sparse
            blocks, not the common case) but real, so still handled
            explicitly rather than assumed away by free_total > 0, which
            only counts occupancy and says nothing about reservation */

        if (fresh_batch) {
            h->dbid_generation[h->auto_dbid]++; /* a NEW batch just claimed
                this dbid -- see dbid_generation's comment in
                ads_internal.h. Bumped here (after the search), using
                whichever dbid was ACTUALLY chosen, since the search above
                can skip forward past full/reserved DBIDs and land
                somewhere other than the initial guess. */
        }

        dbid = h->auto_dbid;
        drid = h->auto_drid;
        h->last_send_ns = now;
    }

    ADSSlot *slot = &h->slots[ads_addr_idx(dbid, drid)];
    memset(slot, 0, sizeof(*slot));
    slot->to = to; slot->from = from; slot->dbid = dbid; slot->drid = drid;
    if (verb) strncpy(slot->verb, verb, ADS_VERB_MAX - 1);
    if (fn)   strncpy(slot->fn,   fn,   ADS_FN_MAX - 1);
    if (type) strncpy(slot->type, type, ADS_TYPE_MAX - 1);
    if (key)  strncpy(slot->key,  key,  ADS_KEY_MAX - 1);

    uint8_t st = ADS_ST_OCCUPIED | ADS_ST_COMPLETE;

    if (value_len <= ADS_VALUE_MAX) {
        if (value && value_len) memcpy(slot->value, value, value_len);
        slot->value_len = (uint16_t)value_len; /* the actual fix: record the
            real length as sent, so a payload with an embedded NUL byte
            round-trips correctly instead of getting silently truncated by
            a strnlen guess on the way back out */
    } else {
        int64_t off = ads_arena_alloc(r, value_len);
        if (off < 0) {
            memset(slot, 0, sizeof(*slot));
            ads_unlock(h);
            return ADS_ERR_ARENA_FULL;
        }
        memcpy((char *)ads_region_arena_ptr(r) + off, value, value_len);
        ADSValueRef ref = { ADS_PTR_MAGIC, (uint64_t)off, value_len };
        memcpy(slot->value, &ref, sizeof(ref));
        st |= ADS_ST_POINTER;
    }

    ads_st_set(h, dbid, drid, st);
    h->timestamp_ns[ads_addr_idx(dbid, drid)] = ads_now_ns();
    h->dbid_free_count[dbid]--;
    h->free_total--;
    _free_unlink(h, ads_addr_idx(dbid, drid), dbid);
    _key_link(h, ads_addr_idx(dbid, drid));
    _to_link(h, ads_addr_idx(dbid, drid));
    _ready_link(h, ads_addr_idx(dbid, drid));
    _record_event(r, ADS_EVENT_SEND, slot, st);

    ads_unlock(h);
    return ((int32_t)dbid << 8) | drid;
}

/* ── Receive by explicit address ─────────────────────────────────────── */

static void _reclaim(ADSRegion *r, uint8_t dbid, uint8_t drid) {
    ADSRegionHeader *h = r->hdr;
    ADSSlot *slot = &h->slots[ads_addr_idx(dbid, drid)];
    uint8_t st = ads_st_get(h, dbid, drid);
    if (st & ADS_ST_POINTER) {
        ADSValueRef ref;
        memcpy(&ref, slot->value, sizeof(ref));
        ads_arena_free(r, ref.offset, ref.length);
    }
    _key_unlink(h, ads_addr_idx(dbid, drid));
    _to_unlink(h, ads_addr_idx(dbid, drid));
    _ready_unlink(h, ads_addr_idx(dbid, drid));
    memset(slot, 0, sizeof(*slot));
    ads_st_set(h, dbid, drid, ADS_ST_FREE);
    h->dbid_free_count[dbid]++;
    h->free_total++;
    _free_link(h, ads_addr_idx(dbid, drid), dbid);
}

int ads_dispatch_receive(ADSRegion *r, uint8_t dbid, uint8_t drid, ADSMessage *out, int consume) {
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    uint8_t st = ads_st_get(h, dbid, drid);
    if (!(st & ADS_ST_OCCUPIED) || !(st & ADS_ST_COMPLETE)) {
        ads_unlock(h);
        return ADS_ERR_EMPTY;
    }
    _copy_out(r, &h->slots[ads_addr_idx(dbid, drid)], out);
    if (consume) {
        _record_event(r, ADS_EVENT_CONSUMED, &h->slots[ads_addr_idx(dbid, drid)], st);
        _reclaim(r, dbid, drid);
    }
    ads_unlock(h);
    return ADS_OK;
}

/* ── Receive by key (linear scan) ────────────────────────────────────── */

/* Shared implementation behind ads_dispatch_receive_by_key,
 * ads_dispatch_peek_by_key, and the *_filtered variants.
 *
 * verb_filter/fn_prefix let a caller narrow WHICH matching-key slot it
 * actually wants, rather than unconditionally taking whatever the scan
 * happens to reach first. This is what closes a real head-of-line-
 * blocking hazard the plain by-key scan has under concurrent same-key
 * traffic: a binding that sends a multi-part struct
 * puts a struct's header AND all its field chunks under one shared `key`
 * (the struct's name) so they're discoverable at all -- but that means
 * an abandoned or still-in-flight chunk belonging to an UNRELATED struct
 * instance (same name, different sender/batch) can sit at a lower
 * address than the chunk a given caller actually wants. Before this
 * existed, a caller had no way to ask the native scan to look past that
 * slot; the only options were "take the first key match" (risks
 * consuming/reporting the wrong slot) or "peek, reject, and give up"
 * (the caller-side workaround, which is safe but means the
 * abandoned slot blocks that key's discovery FOREVER, since nothing
 * else will ever consume it either). Filtering inside the scan itself
 * means a mismatched slot is simply skipped -- left completely
 * untouched, exactly like today, but no longer treated as "the answer",
 * so the scan keeps looking for a real match instead of stopping.
 *
 *   verb_filter : exact match against slot->verb if non-NULL, any verb
 *                 accepted if NULL
 *   fn_prefix   : slot->fn must start with this string if non-NULL, any
 *                 fn accepted if NULL (comparison length is
 *                 strlen(fn_prefix), so this is a genuine prefix match,
 *                 not a full-field one -- needed since such a
 *                 binding's fn = "batchId:fieldName" convention means the full fn
 *                 value differs per field even within one batch)
 *   consume     : reclaim the slot on a match (real receive) or leave it
 *                 untouched (peek)
 *
 * Still an O(65536) worst-case scan per call, same complexity note as
 * before -- this doesn't change that, it changes CORRECTNESS: which slot
 * a match returns when more than one shares the same key.
 */
static int _receive_by_key_impl(ADSRegion *r, const char *key,
                                 const char *verb_filter, const char *fn_prefix,
                                 int consume, ADSMessage *out) {
    if (!key) return ADS_ERR_ARGS;
    size_t fn_prefix_len = fn_prefix ? strlen(fn_prefix) : 0;
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    int32_t bucket = (int32_t)(ads_key_hash(key) & (ADS_KEY_HASH_BUCKETS - 1));
    int32_t idx = h->key_bucket_head[bucket];
    while (idx >= 0) {
        int32_t next = h->key_chain_next[idx]; /* grab before a match's
            _reclaim below invalidates this node's own next pointer */
        /* Atomic load, not a plain read: Ping/Pong/MarkError/MarkClean
         * now write this same byte lock-free (see
         * _st_set_bit_if_occupied above), so every read of state[]
         * anywhere -- even ones already inside ads_lock, like this one --
         * needs to be atomic too, or this becomes a mix of atomic and
         * non-atomic access to the same memory, which is undefined
         * behavior regardless of what the hardware happens to tolerate. */
        uint8_t st = __atomic_load_n(&h->state[idx], __ATOMIC_RELAXED);
        if ((st & ADS_ST_OCCUPIED) && (st & ADS_ST_COMPLETE)) {
            ADSSlot *slot = &h->slots[idx];
            if (strncmp(slot->key, key, ADS_KEY_MAX) == 0 &&
                (!verb_filter || strncmp(slot->verb, verb_filter, ADS_VERB_MAX) == 0) &&
                (!fn_prefix || strncmp(slot->fn, fn_prefix, fn_prefix_len) == 0)) {
                _copy_out(r, slot, out);
                if (consume) {
                    _record_event(r, ADS_EVENT_CONSUMED, slot, st);
                    _reclaim(r, (uint8_t)(idx / ADS_DIM), (uint8_t)(idx % ADS_DIM));
                }
                ads_unlock(h);
                return ADS_OK;
            }
        }
        idx = next;
    }
    ads_unlock(h);
    return ADS_ERR_EMPTY;
}

int ads_dispatch_receive_by_key(ADSRegion *r, const char *key, ADSMessage *out) {
    return _receive_by_key_impl(r, key, NULL, NULL, /*consume=*/1, out);
}

int ads_dispatch_peek_by_key(ADSRegion *r, const char *key, ADSMessage *out) {
    /* True non-consuming peek -- previously ads.h had no by-key peek at
     * all, so a binding had to emulate one by calling the
     * consuming ADS_ReceiveByKey and immediately re-Sending the exact
     * same message back to the exact same address. That works, but it's
     * two separate lock acquisitions with a real (if narrow) window in
     * between where the slot is genuinely gone -- another auto-assigned
     * Send could in principle land there, or another by-key/by-to
     * receive on a DIFFERENT key/to filter that happens to also match
     * could grab it first, before the resend puts it back. A real peek
     * closes that window entirely: one lock, read-only, done. */
    return _receive_by_key_impl(r, key, NULL, NULL, /*consume=*/0, out);
}

int ads_dispatch_receive_by_key_filtered(ADSRegion *r, const char *key,
                                          const char *verb_filter, const char *fn_prefix,
                                          ADSMessage *out) {
    return _receive_by_key_impl(r, key, verb_filter, fn_prefix, /*consume=*/1, out);
}

int ads_dispatch_peek_by_key_filtered(ADSRegion *r, const char *key,
                                       const char *verb_filter, const char *fn_prefix,
                                       ADSMessage *out) {
    return _receive_by_key_impl(r, key, verb_filter, fn_prefix, /*consume=*/0, out);
}
/* Was an O(65536) worst-case scan per call; now walks only the addresses
 * that actually share this key's hash bucket (bounded by live collisions
 * in that bucket, not by the size of the address space) — see the index
 * comment block in ads_internal.h. The filter semantics above (which
 * matching-key slot a caller actually gets back) are unchanged from
 * before this rewrite. */

/* ── Receive by TO (wildcard scan) ───────────────────────────────────── */

static int _receive_by_to_impl(ADSRegion *r, int16_t to_filter, int consume, ADSMessage *out) {
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    if (to_filter >= 0) {
        /* O(1)-average: walk only addresses actually targeting this
         * `to`, instead of all 65536. See index comment block in
         * ads_internal.h. */
        int32_t idx = h->to_bucket_head[(uint8_t)to_filter];
        while (idx >= 0) {
            int32_t next = h->to_chain_next[idx];
            uint8_t st = __atomic_load_n(&h->state[idx], __ATOMIC_RELAXED);
            if ((st & ADS_ST_OCCUPIED) && (st & ADS_ST_COMPLETE)) {
                _copy_out(r, &h->slots[idx], out);
                if (consume) {
                    _record_event(r, ADS_EVENT_CONSUMED, &h->slots[idx], st);
                    _reclaim(r, (uint8_t)(idx / ADS_DIM), (uint8_t)(idx % ADS_DIM));
                }
                ads_unlock(h);
                return ADS_OK;
            }
            idx = next;
        }
        ads_unlock(h);
        return ADS_ERR_EMPTY;
    }
    /* Wildcard (to_filter < 0, "any recipient"): walks the global ready
     * list instead of all 65536 addresses -- O(1) average, same
     * complexity class as the to_filter>=0 branch just above, closing
     * what used to be the one remaining linear-scan path in this
     * function (see ads_internal.h's doc comment on ready_head for the
     * full story). The occupied+complete check below is technically
     * always true for anything actually in this list (that's the
     * invariant the list maintains), but kept anyway as cheap defense in
     * depth, matching the to_filter>=0 branch's own style just above. */
    int32_t idx = h->ready_head;
    while (idx >= 0) {
        int32_t next = h->ready_chain_next[idx];
        uint8_t st = __atomic_load_n(&h->state[idx], __ATOMIC_RELAXED);
        if ((st & ADS_ST_OCCUPIED) && (st & ADS_ST_COMPLETE)) {
            _copy_out(r, &h->slots[idx], out);
            if (consume) {
                _record_event(r, ADS_EVENT_CONSUMED, &h->slots[idx], st);
                _reclaim(r, (uint8_t)(idx / ADS_DIM), (uint8_t)(idx % ADS_DIM));
            }
            ads_unlock(h);
            return ADS_OK;
        }
        idx = next;
    }
    ads_unlock(h);
    return ADS_ERR_EMPTY;
}

int ads_dispatch_receive_by_to(ADSRegion *r, int16_t to_filter, ADSMessage *out) {
    return _receive_by_to_impl(r, to_filter, /*consume=*/1, out);
}

int ads_dispatch_peek_by_to(ADSRegion *r, int16_t to_filter, ADSMessage *out) {
    /* Same real-peek fix as ads_dispatch_peek_by_key -- closes the same
     * receive-then-resend emulation gap ADSBridge.c's peekByTo used to
     * need, for the same reason. */
    return _receive_by_to_impl(r, to_filter, /*consume=*/0, out);
}

/* ── Ping / Timeout / Clean sweep ─────────────────────────────────────── */

uint32_t ads_dispatch_get_dbid_generation(ADSRegion *r, uint8_t dbid) {
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    uint32_t gen = h->dbid_generation[dbid];
    ads_unlock(h);
    return gen;
}

int ads_dispatch_ping(ADSRegion *r, uint8_t dbid, uint8_t drid) {
    /* Lock-free -- see _st_set_bit_if_occupied's comment block above for
     * why this doesn't need ads_lock/ads_unlock at all anymore. */
    int idx = ads_addr_idx(dbid, drid);
    return _st_set_bit_if_occupied(r->hdr, idx, ADS_ST_PING) ? ADS_OK : ADS_ERR_INVALID_ADDR;
}

int ads_dispatch_pong(ADSRegion *r, uint8_t dbid, uint8_t drid) {
    /* The confirmation half of the Ping/Pong liveness pair -- see the
     * ADS_Ping doc in ads.h for the full model. Deliberately identical
     * shape to ads_dispatch_ping: same OCCUPIED precondition, same
     * "just a flag, don't touch the message" behavior, same lock-free
     * scheme. Doesn't require ADS_ST_PING to already be set -- a process
     * is free to pong proactively rather than strictly in response, same
     * as Ping isn't gated on anything beyond the address being open. */
    int idx = ads_addr_idx(dbid, drid);
    return _st_set_bit_if_occupied(r->hdr, idx, ADS_ST_PONG) ? ADS_OK : ADS_ERR_INVALID_ADDR;
}

// ── RTP (Reserve To Process) ────────────────────────────────────────────

int ads_dispatch_reserve_range(ADSRegion *r, uint8_t dbid,
                                uint8_t drid_start, uint8_t drid_end, uint8_t owner) {
    if (drid_start > drid_end) return ADS_ERR_ARGS;
    ADSRegionHeader *h = r->hdr;
    uint64_t now = ads_now_ns();
    ads_lock(h);
    /* All-or-nothing: check the whole range for a conflicting owner
     * BEFORE claiming anything, so a failed reservation never leaves a
     * partial claim behind. */
    for (int drid = drid_start; drid <= drid_end; drid++) {
        int16_t cur = h->addr_owner[ads_addr_idx(dbid, (uint8_t)drid)];
        if (cur != -1 && cur != (int16_t)owner) {
            ads_unlock(h);
            return ADS_ERR_ALREADY_EXISTS;
        }
    }
    for (int drid = drid_start; drid <= drid_end; drid++) {
        int idx = ads_addr_idx(dbid, (uint8_t)drid);
        if (h->addr_owner[idx] == -1) _reserved_link(h, idx); /* fresh
            claim only -- a renewal (already owned by this same owner,
            already validated above) is already linked, must not be
            linked a second time */
        h->addr_owner[idx] = (int16_t)owner;
        h->owner_reserved_ns[idx] = now; /* fresh claim AND renewal both
            stamp this -- calling ADS_ReserveRange again on your own
            existing reservation IS how you renew its lease. */
    }
    ads_unlock(h);
    return ADS_OK;
}

int ads_dispatch_sweep_reservations(ADSRegion *r, uint64_t timeout_ns) {
    /* Walks the reserved-address chain (see ads_internal.h's doc comment
     * on reserved_head) instead of scanning all 65536 addresses --
     * O(k) in the number of actually-reserved addresses, not always
     * O(65536). Otherwise the same behavior as before: expire anything
     * whose reservation is older than timeout_ns, per ADS_ReserveRange's
     * doc this never touches slot/value data at all, only ownership
     * metadata, so it's safe to run frequently without any risk of
     * interfering with real message traffic. */
    ADSRegionHeader *h = r->hdr;
    int released = 0;
    uint64_t now = ads_now_ns();
    ads_lock(h);
    int32_t idx = h->reserved_head;
    while (idx >= 0) {
        int32_t next = h->reserved_chain_next[idx]; /* saved before any
            possible unlink below invalidates it */
        if ((now - h->owner_reserved_ns[idx]) > timeout_ns) {
            _reserved_unlink(h, idx);
            h->addr_owner[idx] = -1;
            released++;
        }
        idx = next;
    }
    ads_unlock(h);
    return released;
}

int ads_dispatch_release_range(ADSRegion *r, uint8_t dbid,
                                uint8_t drid_start, uint8_t drid_end, uint8_t owner) {
    if (drid_start > drid_end) return ADS_ERR_ARGS;
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    /* Only release what `owner` actually holds -- addresses in the range
     * reserved to someone else are left untouched. Unlike Reserve, this
     * isn't all-or-nothing: there's no contention risk in giving back
     * your own claim, so a partial match is fine, not an error. */
    for (int drid = drid_start; drid <= drid_end; drid++) {
        int idx = ads_addr_idx(dbid, (uint8_t)drid);
        if (h->addr_owner[idx] == (int16_t)owner) {
            _reserved_unlink(h, idx);
            h->addr_owner[idx] = -1;
        }
    }
    ads_unlock(h);
    return ADS_OK;
}

int ads_dispatch_force_release_range(ADSRegion *r, uint8_t dbid,
                                      uint8_t drid_start, uint8_t drid_end) {
    /* Same shape as ads_dispatch_release_range, deliberately with the
     * owner check removed -- see ADS_ForceReleaseRange's doc in ads.h for
     * when this is the right call instead of waiting on
     * ADS_SweepReservations. This does NOT attempt to solve RTP's
     * fundamental liveness gap (ADS still has no way to independently
     * verify an owner is actually gone -- see ADS_AUDIT.md item #3); it
     * just gives a caller who already has that answer from somewhere
     * else (their own connection/heartbeat layer, an out-of-band
     * disconnect event) a way to act on it immediately instead of
     * waiting out a timeout designed for the case where nobody else
     * knows better. */
    if (drid_start > drid_end) return ADS_ERR_ARGS;
    ADSRegionHeader *h = r->hdr;
    int released = 0;
    ads_lock(h);
    for (int drid = drid_start; drid <= drid_end; drid++) {
        int idx = ads_addr_idx(dbid, (uint8_t)drid);
        if (h->addr_owner[idx] != -1) {
            _reserved_unlink(h, idx);
            h->addr_owner[idx] = -1;
            released++;
        }
    }
    ads_unlock(h);
    return released;
}

int ads_dispatch_get_reservation_age(ADSRegion *r, uint8_t dbid, uint8_t drid,
                                      uint64_t *age_ns_out) {
    /* Read-only, additive: lets a caller build its own smarter/adaptive
     * liveness policy on top of the raw lease timestamp instead of only
     * ADS_SweepReservations' single global timeout -- e.g. escalating
     * suspicion after N seconds before actually force-releasing, or a
     * per-owner-class timeout. Doesn't change RTP's semantics at all,
     * just exposes a number that was already being tracked internally. */
    ADSRegionHeader *h = r->hdr;
    int idx = ads_addr_idx(dbid, drid);
    ads_lock(h);
    if (h->addr_owner[idx] == -1) {
        ads_unlock(h);
        return ADS_ERR_INVALID_ADDR; /* not currently reserved -- nothing to report */
    }
    uint64_t reserved_at = h->owner_reserved_ns[idx];
    ads_unlock(h);
    uint64_t now = ads_now_ns();
    *age_ns_out = (now > reserved_at) ? (now - reserved_at) : 0;
    return ADS_OK;
}

int ads_dispatch_get_owner(ADSRegion *r, uint8_t dbid, uint8_t drid, int16_t *owner_out) {
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    *owner_out = h->addr_owner[ads_addr_idx(dbid, drid)];
    ads_unlock(h);
    return ADS_OK;
}

int ads_dispatch_mark_error(ADSRegion *r, uint8_t dbid, uint8_t drid) {
    /* "Error is also considered a Timeout" — same bit, always implies
     * COMPLETE (per spec: timeout is treated as completed always).
     * Lock-free, same scheme as Ping/Pong above. */
    int idx = ads_addr_idx(dbid, drid);
    return _st_set_bit_if_occupied(r->hdr, idx, (uint8_t)(ADS_ST_TIMEOUT | ADS_ST_COMPLETE))
        ? ADS_OK : ADS_ERR_INVALID_ADDR;
}

int ads_dispatch_mark_clean(ADSRegion *r, uint8_t dbid, uint8_t drid) {
    /* The actual fix for a real, pre-existing gap: before this function
     * existed, NOTHING reachable through the public API ever set
     * ADS_ST_CLEAN, which ads_dispatch_sweep's documented state machine
     * (occupied -> complete -> [ping|timeout] -> clean -> free) requires
     * before it will reclaim anything -- meaning ADS_Sweep could not
     * actually reclaim a single slot through legitimate public-API use,
     * ever (found while testing the Observer subsystem).
     *
     * Deliberately permissive, matching ads_dispatch_mark_error just
     * above: only requires OCCUPIED, not that the slot is also already
     * COMPLETE/TIMEOUT. ads_dispatch_sweep's own gate
     * (`(st & ADS_ST_CLEAN) && (COMPLETE || TIMEOUT)`) is what actually
     * protects against reclaiming something prematurely -- this
     * function doesn't need to duplicate that check, it just lets a
     * caller assert "I'm done with this one" whenever it wants to.
     * Lock-free, same scheme as Ping/Pong/MarkError above. */
    int idx = ads_addr_idx(dbid, drid);
    return _st_set_bit_if_occupied(r->hdr, idx, ADS_ST_CLEAN) ? ADS_OK : ADS_ERR_INVALID_ADDR;
}

int ads_dispatch_check_timeouts(ADSRegion *r, uint64_t timeout_ns) {
    ADSRegionHeader *h = r->hdr;
    int marked = 0;
    uint64_t now = ads_now_ns();
    ads_lock(h);
    for (int i = 0; i < ADS_ADDR_COUNT; i++) {
        uint8_t st = __atomic_load_n(&h->state[i], __ATOMIC_RELAXED);
        if ((st & ADS_ST_OCCUPIED) && !(st & ADS_ST_COMPLETE) &&
            (now - h->timestamp_ns[i]) > timeout_ns) {
            uint8_t desired = (uint8_t)(st | ADS_ST_TIMEOUT | ADS_ST_COMPLETE);
            /* CAS, not a blind overwrite: this loop holds the region
             * lock (which still serializes it against Send/_reclaim/
             * other check_timeouts calls), but Ping/Pong/MarkError/
             * MarkClean now run lock-free (see _st_set_bit_if_occupied
             * above) and could OR a flag into this exact byte between
             * our read and our write. A plain store here would silently
             * lose that update; the CAS either applies cleanly or
             * (on the rare concurrent-flag-set collision) fails and we
             * just skip this address for this pass -- safe, since this
             * is periodic housekeeping and the same address is
             * re-examined next call, per this function's own doc
             * comment. */
            if (__atomic_compare_exchange_n(&h->state[i], &st, desired, 0,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                /* Defensive, currently unreachable in this codebase as it
                 * stands: ADS_ST_OCCUPIED is only ever set in
                 * ads_dispatch_send, always together with ADS_ST_COMPLETE
                 * (confirmed by grep across this file), so a slot reaching
                 * this branch at all can't currently happen. If that ever
                 * changes, this slot just became ready for the first time
                 * and needs linking here (ads_dispatch_send won't have done
                 * it, since it was OCCUPIED-without-COMPLETE at send time) --
                 * left in rather than assumed away, so this doesn't become a
                 * landmine for whoever adds that path later. */
                _ready_link(h, i);
                marked++;
            }
        }
    }
    ads_unlock(h);
    return marked;
}

int ads_dispatch_sweep(ADSRegion *r) {
    ADSRegionHeader *h = r->hdr;
    int reclaimed = 0;
    ads_lock(h);
    for (int dbid = 0; dbid < ADS_DIM; dbid++) {
        for (int drid = 0; drid < ADS_DIM; drid++) {
            int idx = ads_addr_idx((uint8_t)dbid, (uint8_t)drid);
            uint8_t st = __atomic_load_n(&h->state[idx], __ATOMIC_RELAXED);
            int done = (st & ADS_ST_COMPLETE) || (st & ADS_ST_TIMEOUT);
            if ((st & ADS_ST_CLEAN) && done) {
                _record_event(r, ADS_EVENT_RECLAIMED, &h->slots[idx], st);
                _reclaim(r, (uint8_t)dbid, (uint8_t)drid);
                reclaimed++;
            }
        }
    }
    ads_unlock(h);
    return reclaimed;
}

/* ── Observer subsystem ──────────────────────────────────────────────── */

int ads_dispatch_observer_attach(ADSRegion *r, uint64_t capacity_hint) {
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    int rc = ads_region_ensure_events(r, capacity_hint);
    if (rc == ADS_OK) h->observer_count++;
    ads_unlock(h);
    return rc;
}

int ads_dispatch_observer_detach(ADSRegion *r) {
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    /* Idempotent/defensive: never go negative even if a caller detaches
     * more times than it attached (mirrors ADS_Detach's own tolerance for
     * being called on an already-detached pointer). */
    if (h->observer_count > 0) h->observer_count--;
    ads_unlock(h);
    return ADS_OK;
}

/* ADS_ObserverGetCapacity — lets a caller find out the event ring's REAL
 * capacity, as opposed to whatever capacity_hint they may have passed to
 * their own ADS_ObserverAttach call.
 *
 * Why this needs to exist at all: the ring is created ONCE, lazily, by
 * whichever process's ADS_ObserverAttach call happens to run first for
 * this region (see ads_region_ensure_events) -- every subsequent
 * attacher's capacity_hint is silently ignored if the ring already
 * exists, with no signal back to that caller that their hint didn't take
 * effect. A second observer expecting (say) a 16384-event ring, when the
 * first observer already created it at the smaller 8192-event default,
 * has no way to detect that mismatch except indirectly, after the fact,
 * via unexpectedly high `dropped` counts on ADS_ObserverReadEvents --
 * this makes the check direct and immediate instead.
 */
int ads_dispatch_observer_get_capacity(ADSRegion *r, uint64_t *capacity_out) {
    if (!capacity_out) return ADS_ERR_ARGS;
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);
    uint64_t cap = h->event_ring_capacity;
    ads_unlock(h);
    if (cap == 0) {
        /* No observer has ever attached to this region -- nothing to
         * report. Distinguishable from "found it, capacity is 0" (which
         * can't actually happen -- ads_region_ensure_events always sets
         * a nonzero capacity) so a caller can tell "not attached yet"
         * apart from a genuine reading. */
        return ADS_ERR_NOT_FOUND;
    }
    *capacity_out = cap;
    return ADS_OK;
}

int ads_dispatch_observer_read_events(ADSRegion *r, uint64_t after_seq,
                                       ADSEvent *out, int max_events,
                                       uint64_t *dropped_out) {
    if (!out || max_events <= 0) return ADS_ERR_ARGS;
    ADSRegionHeader *h = r->hdr;
    ads_lock(h);

    if (h->event_ring_capacity == 0) {
        /* Nobody has ever attached an observer to this region -- the
         * ring doesn't exist. Not an error: just nothing to read. */
        ads_unlock(h);
        if (dropped_out) *dropped_out = 0;
        return 0;
    }
    if (!r->events) {
        /* This process is reading events but has never mapped the ring
         * itself (e.g. it attached to the region before any observer
         * existed, and is only now calling ReadEvents directly without
         * ever having called ObserverAttach itself -- unusual, but nothing
         * stops a caller from reading without also being counted as an
         * observer). Map it the same lazy way _record_event does. */
        if (ads_region_ensure_events(r, 0) != ADS_OK) {
            ads_unlock(h);
            return ADS_ERR_MAP;
        }
    }

    uint64_t capacity = h->event_ring_capacity;
    uint64_t write_seq = h->event_write_seq; /* next seq that WILL be written */

    /* The oldest sequence number still actually present in the ring.
     * Anything before this has already been overwritten. */
    uint64_t oldest_present = (write_seq > capacity) ? (write_seq - capacity) : 0;

    /* after_seq==0 is the sentinel for "I haven't read anything yet,
     * start from the very beginning" -- NOT "resume after real event
     * seq 0" (event sequence numbers start at 0, so treating 0 as an
     * ordinary "last seen" value would skip the very first event ever
     * recorded). The one narrow edge case this can't distinguish --
     * deliberately resuming after having seen ONLY seq 0 and nothing
     * else -- is negligible for a debugging/capture tool: it just means
     * that specific replay also re-includes event 0, not that anything
     * is lost. */
    uint64_t start = (after_seq == 0) ? 0 : after_seq + 1;
    uint64_t dropped = 0;
    if (start < oldest_present) {
        dropped = oldest_present - start;
        start = oldest_present;
    }

    ADSEvent *ring = (ADSEvent *)r->events;
    int n = 0;
    for (uint64_t seq = start; seq < write_seq && n < max_events; seq++) {
        out[n++] = ring[seq % capacity];
    }

    ads_unlock(h);
    if (dropped_out) *dropped_out = dropped;
    return n;
}
