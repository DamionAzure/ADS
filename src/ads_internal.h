/* ══════════════════════════════════════════════════════════════════════════
 * ads_internal.h — private layout shared by the runtime modules.
 * Not installed, not part of the public ABI (ads.h is the only public
 * surface). Every .c file in src/ includes this.
 * ══════════════════════════════════════════════════════════════════════════
 */
#ifndef ADS_INTERNAL_H
#define ADS_INTERNAL_H

#include <stdint.h>
#include <string.h>
#include "../include/ads.h"

/* ── ADF wire slot — the actual message record, exactly 512 bytes ───────
 * 4 (addr) + 20 (verb) + 40 (fn) + 12 (type) + 36 (key) + 2 (value_len)
 * + 398 (value) = 512
 *
 * type+key are a fixed 48-byte budget split between them (was 24/24; now
 * 12/36 since type is just a short primitive-type tag -- "uint8", "Bool",
 * "Float64" -- while key is a variable name and benefits from the room).
 *
 * value_len: added to fix a real bug -- the value field is documented as
 * raw bytes, not a C string, but the inline (non-arena) receive path used
 * to recover the length with strnlen(value, ADS_VALUE_MAX), which silently
 * truncates at the first embedded NUL byte. Any binary payload containing
 * a zero byte anywhere before its true end (extremely normal for actual
 * "bytes", not just text) came back shorter than what was sent, with no
 * error. This field makes the wire format actually match what it already
 * claimed to be: ads_dispatch_send now writes the real length here
 * whenever it stores inline, and _copy_out reads it directly instead of
 * re-deriving it by scanning for a NUL that may not mean what it used to
 * think it meant. Costs 2 bytes, taken out of value's own budget (400 ->
 * 398) specifically so the slot's total stays at exactly 512 -- nothing
 * else about the layout changes size.
 *
 * This is the ONLY struct any other language's translator needs to know
 * about to read a slot directly out of shared memory byte-for-byte.
 * ────────────────────────────────────────────────────────────────────── */
#define ADS_VERB_MAX   20
#define ADS_FN_MAX     40
#define ADS_TYPE_MAX   12
#define ADS_KEY_MAX    36
#define ADS_VALUE_MAX  398

typedef struct {
    uint8_t  to, from, dbid, drid;        /* 4   */
    char     verb[ADS_VERB_MAX];          /* 20  */
    char     fn[ADS_FN_MAX];              /* 40  */
    char     type[ADS_TYPE_MAX];          /* 12  */
    char     key[ADS_KEY_MAX];            /* 36  */
    uint16_t value_len;                   /* 2   -- real inline length, bytes not a C-string length */
    char     value[ADS_VALUE_MAX];        /* 398 */
} ADSSlot;                                /* = 512 bytes, always */

/* When ADS_ST_POINTER is set on a slot's state byte, `value[]` doesn't
 * hold the payload directly — it holds this small header instead (well
 * under 400 bytes), pointing into the region's overflow arena.          */
typedef struct {
    uint32_t magic;      /* ADS_PTR_MAGIC, sanity check                  */
    uint64_t offset;      /* byte offset into the arena mapping           */
    uint32_t length;       /* real payload length                          */
} ADSValueRef;
#define ADS_PTR_MAGIC 0x41445056u /* "ADPV" */
#define ADS_REGION_MAGIC 0x41445352u /* "ADSR" */

/* Bumped whenever ADSRegionHeader's shared-memory layout changes in a
 * way that makes an old build's understanding of it wrong (a new field,
 * a moved field, a resized array -- anything that shifts byte offsets).
 * NOT bumped for a public ads.h API addition that doesn't touch this
 * struct (e.g. a new function). Checked on ADS_Attach (see
 * ads_region_attach) -- there is no cross-version compatibility story
 * for this layout, so a mismatch fails cleanly (ADS_ERR_VERSION_MISMATCH)
 * instead of silently misinterpreting bytes at the wrong offsets.
 * This starts at 1 here, not because this is the first version of ADS
 * ever written, but because it's the first version of ADS that actually
 * checks -- every prior layout change (the key/to hash indexes, the
 * ready list, the reserved-address list, the Observer event-ring
 * bookkeeping) shipped with no version tracking at all. Bump this the
 * next time ANY of this struct's fields change shape. */
#define ADS_ABI_VERSION 4u  /* bumped 1 -> 2: added last_send_seq[] for
                                ADSEvent.send_seq correlation (see below
                                and ads.h's ADSEvent doc comment).
                                bumped 2 -> 3: added free_bucket_head[]/
                                free_chain_next[]/free_chain_prev[], the
                                per-DBID free-address index (the author's
                                original ABI 3, recovered from
                                ADS_ABI3_and_XABI4.zip).
                                bumped 3 -> 4: ADSRegionHeader cache-line
                                layout -- lock isolated on its own 64-byte
                                line, each attach lease on its own line --
                                plus the layout fingerprint and the
                                introspection exports. */
#define ADS_CACHE_LINE 64

/* ── The State Table + slot table + timestamps are ALWAYS fixed-size:
 * 256 x 256 = 65536 addresses, 1:1 with physical slots (no ring buffer,
 * no indirection — DBID:DRID *is* the physical index). Per spec.md Q&A:
 * "each one byte is referencing an address so 000:000 is equal to a byte."
 * 000:000 is now a VALID address (the old ban is lifted) — the entire
 * 65536-slot square is usable.
 *
 *   state[65536]        ->   64 KB   (the State Table proper, 1B/address)
 *   timestamp_ns[65536] ->  512 KB   (internal bookkeeping only — NOT
 *                                      part of the 512B wire format, used
 *                                      solely by ADS_CheckTimeouts)
 *   slots[65536]         ->  32 MB   (the ADF wire records)
 *                         ---------
 *                          ~32.56 MB fixed per region, always, regardless
 *                          of allocation mode. Allocation mode only
 *                          governs the separate overflow arena below.
 * ────────────────────────────────────────────────────────────────────── */
#define ADS_DIM        256
#define ADS_ADDR_COUNT (ADS_DIM * ADS_DIM)   /* 65536 */
#define ADS_MAX_ATTACHMENTS 128 /* generous cap on concurrent Create/Attach
    holders of one region -- see the attach_lease_ns comment below. 128 is
    plenty for realistic multi-process use (a game server plus however
    many mod/tool processes); if you ever genuinely need more than 128
    simultaneous attachments to a single region, that's worth a design
    conversation, not just a bigger number here. */
#define ADS_KEY_HASH_BUCKETS 8192 /* power of two -- cheap masking, see the
    key/to index comment block below */

/* strnlen is POSIX, not ISO C11: under plain -std=c11 it is undeclared, and
 * an implicit declaration is a hard error on newer compilers (GCC 14+,
 * Clang 16+). A local bounded length keeps the build free of any
 * feature-test-macro dependency, which matters because several .c files
 * include <string.h> before this header. */
static inline size_t ads_bounded_len(const char *s, size_t max) {
    size_t n = 0;
    while (n < max && s[n] != '\0') n++;
    return n;
}

/* Keys longer than 35 chars are mapped to a deterministic short form:
 * first 18 chars + '~' + 16 hex digits of FNV-1a-64 over the FULL key
 * (= 35 chars). Applied identically on Send and on every by-key lookup, so a
 * long name always finds itself; two long names collide only on a 64-bit
 * hash. The stored/returned key is the short form (the full name is not
 * recoverable -- carry it in the value if the receiver needs it). */
static inline const char *ads_key_shorten(const char *key, char out[36]) {
    size_t n = ads_bounded_len(key, 4096);
    if (n <= 35) return key;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; key[i]; i++) { h ^= (unsigned char)key[i]; h *= 1099511628211ull; }
    memcpy(out, key, 18); out[18] = '~';
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) out[19 + i] = hx[(h >> (60 - 4 * i)) & 15];
    out[35] = 0;
    return out;
}

static inline uint32_t ads_key_hash(const char *s) {
    uint32_t h = 2166136261u; /* FNV-1a */
    size_t n = ads_bounded_len(s, ADS_KEY_MAX - 1);
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h;
}

/* One attachment lease, padded to a full cache line. Every ADS call from
 * every process renews its own lease; packed 8-per-line, unrelated
 * processes would fight over the same lines on every single call. */
typedef struct {
    uint64_t ns;                       /* 0 = free; else last renewal time.
                                           Written with relaxed atomics --
                                           see ads_region_acquire.      */
    uint8_t  pad_[ADS_CACHE_LINE - sizeof(uint64_t)];
} ADSLeaseSlot;

typedef struct {
    /* ── Synchronizer state ── */
    volatile int32_t lock;             /* region-wide spinlock; see
                                           ads_synchronizer.c. bit5 of each
                                           state byte is reserved for a
                                           future per-slot lock upgrade. */
    /* The lock gets a whole cache line to itself. Waiters spin-READ it;
     * if the holder's writes to neighbouring header fields landed on the
     * same line, every one of those writes would invalidate every
     * waiter's copy (false sharing). The mapping is page-aligned, so
     * offset 0 is also cache-line aligned. */
    uint8_t  lock_pad_[ADS_CACHE_LINE - sizeof(int32_t)];

    /* ── Region Manager init guard ── */
    uint32_t magic;                    /* ADS_REGION_MAGIC once initialized */
    uint32_t abi_version;              /* ADS_ABI_VERSION at creation time --
                                           checked on attach, see that
                                           constant's doc comment above  */
    uint64_t layout_fingerprint;       /* ads_layout_fingerprint() at creation
                                           time -- ALSO checked on attach.
                                           abi_version is a number a human
                                           has to remember to bump; this is
                                           computed from the real struct
                                           layout, so a forgotten bump still
                                           can't let two incompatible builds
                                           share a region. See ads_region.c. */

    /* ── Cross-process attachment tracking, as a LEASE table rather than a
     * plain counter. Every successful ADS_Create (the one that actually
     * creates it) or ADS_Attach claims one slot here and remembers its
     * index (ADSRegion.lease_slot, process-local); ADS_Destroy clears
     * that slot. Used to know when the LAST process has let go of an id
     * -- see ads_region.c for why this matters (POSIX shm objects don't
     * auto-delete like Windows named mappings do).
     *
     * Why a lease table instead of a plain refcount (which is what this
     * used to be): a plain counter has no way to notice a process that
     * crashed/was killed without calling ADS_Destroy -- it never
     * decrements, so the id leaks forever (and on POSIX, so does the shm
     * segment). Each slot here is instead a timestamp, renewed
     * automatically on every successful ads_region_acquire() from that
     * process (using the region AT ALL is proof of life -- no separate
     * heartbeat call needed). ADS_SweepDeadAttachments(id, timeout_ns),
     * called periodically by whoever already drives your housekeeping
     * (same idea as ADS_Sweep/ADS_CheckTimeouts/ADS_SweepReservations),
     * reclaims any slot nobody's renewed in too long, so a crashed
     * process's hold on this id doesn't last forever even though it
     * never called ADS_Destroy. 0 = free slot; nonzero = last renewal
     * time. 1KB (128 * 8 bytes), negligible against the ~32MB header. */
    ADSLeaseSlot attach_lease[ADS_MAX_ATTACHMENTS];

    /* ── Allocator / Region Manager metadata ── */
    int32_t  mode;                     /* ADSAllocMode                    */
    uint64_t arena_cap;                /* 0 = unbounded (DYNAMIC)         */
    uint64_t arena_committed;          /* bytes currently mapped/usable   */
    uint64_t arena_bump;                /* next never-used offset (bump ptr) */
    uint64_t arena_free_head;          /* offset of first free block, or
                                           UINT64_MAX if none (free list)  */

    /* ── Auto-address assignment (mirrors old auto-batching, now against
     * the State Table instead of a LUT) ── */
    uint8_t  auto_dbid;
    uint8_t  auto_drid;
    uint64_t last_send_ns;

    /* ── Free-slot bookkeeping, purely an auto-assign speedup ──
     * dbid_free_count[d] = how many of DBID d's 256 addresses are
     * currently FREE; free_total = the same, summed across the whole
     * region. Without these, finding a free address when the region is
     * heavily occupied means walking one address at a time even through
     * DBIDs that are entirely full (O(65536) worst case). With them:
     *   - free_total == 0 rejects a full region in O(1), no scan at all.
     *   - otherwise, auto-assign skips a fully-occupied DBID in O(1)
     *     (one array read) instead of stepping through its 256
     *     addresses individually, so the worst case becomes O(256)
     *     DBID-level checks + O(256) address-level steps within the one
     *     DBID that's actually found to have room -- O(512), not
     *     O(65536). Kept in sync at the only two places a slot's
     *     OCCUPIED bit actually flips: ads_dispatch_send (decrement)
     *     and _reclaim (increment) in ads_dispatcher.c. Not part of the
     *     512-byte wire format -- purely internal, like timestamp_ns. */
    uint32_t free_total;
    uint16_t dbid_free_count[ADS_DIM];

    /* ── Per-DBID free-address index — closes the gap dbid_free_count
     * can't: that count says a DBID HAS a free address, not WHICH one, so
     * auto-assign still had to step through up to 256 addresses one at a
     * time to find it (worse, RTP reservation isn't reflected in the
     * count at all, so even that step-through has to skip addresses
     * reserved to someone else). This is a doubly-linked chain of free
     * addresses per DBID, same shape as key_bucket_head/to_bucket_head
     * below (see their comment for the general pattern) — free_bucket_head
     * is the head of DBID d's free-address chain (or -1, no dbid_free_count
     * check needed to know that; an empty chain IS the count being 0),
     * free_chain_next/prev thread through it, indexed by full address idx
     * like every other chain here. Linked on _reclaim (address goes
     * free), unlinked on ads_dispatch_send's occupy path (address stops
     * being free) — the same two choke points that already keep
     * dbid_free_count/free_total in sync, so this adds no new call sites
     * to get wrong, just two more list ops at each existing one.
     *
     * Auto-assign pops the head of the winning DBID's chain instead of
     * scanning: O(1) to get A free address, then one addr_owner check to
     * confirm it's not reserved to someone else, advancing to the next
     * chain node only on that RTP-collision case (see
     * ads_dispatch_send) — bounded by how many reserved-but-free
     * addresses happen to be at the head of that DBID's chain, not by
     * the DBID's full width. One visible behavior change from the old
     * ascending 0..255 scan: a freshly-reclaimed address goes to the
     * HEAD of its chain (LIFO), so auto-assign now prefers recently-
     * freed addresses over ones that have simply never been touched yet,
     * rather than always climbing upward through a DBID before wrapping.
     * A fresh region's very first fill order is unaffected (see the
     * descending link order in ads_region_create) so this is only
     * observable once reclaim starts happening. Not part of the
     * 512-byte wire format, like every other index here. */
    int32_t  free_bucket_head[ADS_DIM];
    int32_t  free_chain_next[ADS_ADDR_COUNT];
    int32_t  free_chain_prev[ADS_ADDR_COUNT];


    /* ── Batch generation counter, per DBID. Bumped exactly once each time
     * auto-assign's "fresh batch" logic (see ads_dispatch_send) claims a
     * DBID for a NEW batch of related auto-assigned sends -- i.e. once
     * per logical group of messages that share a DBID (e.g. a struct's
     * header + field chunks), not once per individual message within
     * that group.
     *
     * This exists so a multi-chunk reader (e.g. a struct
     * reassembler: read a header claiming N chunks, then read N field
     * slots from that DBID) can detect a real hazard: what if, between
     * reading the header and finishing all N chunks, ANOTHER fresh batch
     * gets auto-assigned into that same DBID (extremely unlikely under
     * normal traffic since a fresh batch always claims the NEXT DBID in
     * sequence, wrapping back to reuse an old one only after all 256 have
     * been used -- but not impossible on a long-running server, and when
     * it does happen, the reader could otherwise silently mix fields
     * from two unrelated batches into one "assembled" result with no way
     * to tell). A reader snapshots ADS_GetDbidGeneration() before
     * starting to read a batch and compares it again after finishing; if
     * it changed, the batch was torn by a DBID reuse and the assembled
     * result must be discarded, not trusted. Purely a detection signal --
     * it doesn't prevent the reuse or block anything, the same way
     * ads_now_ns()-based timestamps elsewhere are read-only signals, not
     * locks. 1KB (256 * 4 bytes), not part of the wire format. */
    uint32_t dbid_generation[ADS_DIM];

    /* ── RTP (Reserve To Process): per-address ownership, INDEPENDENT of
     * occupancy/state. addr_owner[idx] == -1 means unreserved; otherwise
     * it's the participant id (same namespace as `to`/`from` on messages)
     * that has claimed this exact address via ADS_ReserveRange.
     *
     * This does NOT gate explicit Send/Receive/Peek at all -- a reserved
     * address behaves completely normally for anyone who explicitly
     * addresses it (that's usually the whole point: other participants
     * deliver messages INTO a range you've reserved). What it DOES gate
     * is auto-assign (ADS_Send with dbid=drid=0): the search in
     * ads_dispatch_send skips any address reserved to someone other than
     * the sender, so unrelated auto-assigned traffic can never land
     * inside a range some other participant explicitly claimed -- e.g.
     * reserve DBID 0 drid 0-49 for one player so the game engine's own
     * auto-assigned messages never wander into that player's block.
     * This is a collision-avoidance/bookkeeping tool, not an access
     * control mechanism -- consistent with the rest of ADS, which has no
     * access control anywhere else either. 128KB, negligible against the
     * ~32MB header; not part of the 512-byte wire format. */
    int16_t  addr_owner[ADS_ADDR_COUNT];

    /* Last time each reserved address was claimed or renewed (ads_now_ns()
     * at the moment of a successful ADS_ReserveRange touching it). Only
     * meaningful where addr_owner[idx] != -1; unused/stale otherwise.
     * This is what makes RTP a LEASE, not a permanent claim: there's no
     * way for ADS to know a reservation's owning process died (a
     * participant id isn't an OS process id, and ADS has no heartbeat
     * mechanism beyond the advisory Ping/Pong bits, which are per-address
     * message flags, not per-participant liveness) -- so instead, the
     * owner is expected to periodically re-call ADS_ReserveRange on their
     * own reservation to renew it, and whoever drives the periodic
     * housekeeping (a game server's tick loop, same as it would already
     * be calling ADS_Sweep/ADS_CheckTimeouts) calls
     * ADS_SweepReservations(id, timeout_ns) to release any reservation
     * that's gone stale -- e.g. a player disconnected without cleanly
     * calling ADS_ReleaseRange. 512KB, mirrors timestamp_ns above. */
    uint64_t owner_reserved_ns[ADS_ADDR_COUNT];

    /* ── Secondary indexes for ReceiveByKey / ReceiveByTo ────────────────
     * Both were an O(65536) worst-case scan over the whole address grid
     * per call (the _receive_by_key_impl/_receive_by_to_impl comment
     * blocks in ads_dispatcher.c used to note this as the natural next
     * step). Neither needs to be: `to` is a full byte (0..255) so it gets
     * one bucket per value directly, no hash needed. `key` is an
     * arbitrary string so it gets a small hashed bucket table. Both are
     * doubly-linked chains through the addresses themselves (next/prev
     * indexed by address, same idx as state[]/slots[]) so insert/remove
     * are O(1) — hooked in exactly where ads_dispatch_send and _reclaim
     * already are, under the same lock, so this adds no new concurrency
     * surface. Multiple addresses can validly share one key (that's the
     * whole point of the verb_filter/fn_prefix struct-header/field-chunk
     * case above) — the lookup walks every node in that key's chain and
     * applies the same filters as before, it just no longer has to walk
     * every OTHER address in the region to get there.
     *
     * -1 is the sentinel (empty / end-of-chain), same convention as
     * addr_owner above and for the same reason: address 0 (dbid=0,
     * drid=0) is a legitimate address, so there's no spare value left in
     * an unsigned type to mean "none" once all 65536 values are valid.
     * Like addr_owner, these need an explicit -1 fill on fresh region
     * creation (ads_region.c) rather than relying on zero-init.
     *
     * The to_filter<0 wildcard case in ads_dispatch_receive_by_to's impl
     * ("any recipient") used to still scan here — no single-`to` bucket
     * answers that. Fixed by the global ready list declared just below
     * this comment block, which is exactly the "further global
     * ready-list" this used to be left as a documented next step for. */
    int32_t  key_bucket_head[ADS_KEY_HASH_BUCKETS];
    int32_t  key_chain_next[ADS_ADDR_COUNT];
    int32_t  key_chain_prev[ADS_ADDR_COUNT];
    int32_t  to_bucket_head[256];
    int32_t  to_chain_next[ADS_ADDR_COUNT];
    int32_t  to_chain_prev[ADS_ADDR_COUNT];

    /* Global ready list: every OCCUPIED+COMPLETE address, region-wide,
     * threaded through one doubly-linked chain (no buckets needed — this
     * is the "any recipient" case, so there's nothing to bucket BY). This
     * is exactly the "further global ready-list" the comment above used
     * to note as a documented-but-not-yet-done next step for closing the
     * to_filter<0 wildcard scan in ads_dispatch_receive_by_to's impl —
     * done now. Same -1 sentinel convention, same "insert/remove hooked
     * in exactly where ads_dispatch_send/_reclaim already are, under the
     * same lock" reasoning as key/to above, and the same explicit -1
     * fill needed on fresh region creation. One added wrinkle the key/to
     * indexes don't have: ads_dispatch_check_timeouts's existing code
     * checks for (and handles) a slot being OCCUPIED without yet being
     * COMPLETE — nothing in ads_dispatch_send as currently written
     * actually produces that state, but check_timeouts's own logic
     * implies it's meant to be a real possibility, so this list only
     * links a slot once it's genuinely ready (both bits set), and links
     * it from check_timeouts too if that's the call that newly completes
     * it — not just from ads_dispatch_send. */
    int32_t  ready_head;
    int32_t  ready_chain_next[ADS_ADDR_COUNT];
    int32_t  ready_chain_prev[ADS_ADDR_COUNT];

    /* Same idea as ready_head just above, applied to RTP reservations
     * instead of message slots: every address with an active
     * (addr_owner != -1) reservation, threaded through one global chain.
     * ads_dispatch_sweep_reservations used to scan all 65536 addresses
     * every call regardless of how many were actually reserved -- its
     * own doc comment says it's meant to be safe to call frequently,
     * which is exactly the case an unconditional full scan serves
     * worst. Reservations are typically sparse (a handful of dedicated
     * ranges, not most of the address space), so this turns that sweep
     * into O(k) in the number of actually-reserved addresses instead of
     * always O(65536). Linked in ads_dispatch_reserve_range (only on a
     * FRESH claim -- addr_owner was -1 -- not a renewal of an existing
     * reservation by the same owner, which must not double-link),
     * unlinked in ads_dispatch_release_range and in
     * ads_dispatch_sweep_reservations itself when a reservation expires. */
    int32_t  reserved_head;
    int32_t  reserved_chain_next[ADS_ADDR_COUNT];
    int32_t  reserved_chain_prev[ADS_ADDR_COUNT];

    /* ── Observer/event-capture bookkeeping ──────────────────────────────
     * The event ring buffer itself does NOT live in this header — seq
     * ads.h's Observer subsystem doc comment for the full design, but in
     * short: it's a separate, lazily-created shared-memory segment (see
     * ads_region.c's _map_named_create, same pattern as "arena"), sized
     * only when the FIRST ADS_ObserverAttach call actually asks for it —
     * not unconditionally reserved for every region regardless of
     * whether anything ever observes it, the same reasoning that keeps
     * arena's virtual space reservation sparse rather than committed
     * up front. What DOES live here is just enough to coordinate that
     * across processes: how many observers are attached (observer_count
     * — checked, one integer compare, by every Send/Receive/reclaim to
     * decide whether to bother recording anything at all), the ring's
     * capacity once created (0 until then — this is also how a process
     * that attached to the region BEFORE any observer existed knows it
     * needs to lazily map the events segment the next time it's about to
     * record something), and the monotonic write position. */
    volatile int32_t observer_count;
    uint64_t         event_ring_capacity;  /* 0 until first ObserverAttach */
    uint64_t         event_write_seq;      /* monotonic; also the ring's
                                               write cursor via % capacity */

    /* ── The State Table ── */
    uint8_t  state[ADS_ADDR_COUNT];

    /* ── Internal bookkeeping (not on the wire) ── */
    uint64_t timestamp_ns[ADS_ADDR_COUNT];

    /* Per-address "seq of the most recent SEND event recorded at this
     * address" -- purely internal, like timestamp_ns above, and the
     * backing store for ADSEvent.send_seq (see ads.h's doc comment on
     * that field for the full rationale and its one documented
     * limitation). Initialized to ADS_EVENT_SEND_SEQ_UNKNOWN at region
     * creation (ads_region_create), NOT zero -- 0 is a real, valid event
     * seq (the very first event ever recorded), so leaving this
     * zero-initialized like a plain array would make every
     * never-yet-observed address look like it correlates to event 0. */
    uint64_t last_send_seq[ADS_ADDR_COUNT];

    /* ── The ADF slot table, 1:1 with state[] ── */
    ADSSlot  slots[ADS_ADDR_COUNT];
} ADSRegionHeader;

/* The overflow arena is a SEPARATE mapping from the header above, so it
 * can grow (DYNAMIC/AUTO) without ever relocating the fixed-size header —
 * every other attached process keeps a stable pointer to state[]/slots[].
 * ads_region.c owns re-mapping it larger on demand.                     */
typedef struct {
    int64_t          id;
    ADSRegionHeader *hdr;
    void            *arena;        /* base pointer, may change across a grow */
    uint64_t         arena_mapped; /* size currently mapped in THIS process  */
    /* Event ring — NULL/0 until this process actually needs to touch it
     * (either it called ADS_ObserverAttach itself, or it's about to
     * record an event because SOME process has — see _record_event in
     * ads_dispatcher.c). Unlike arena, there's no up-front sparse
     * reservation here: the events segment doesn't exist at all (not
     * even a virtual-address reservation) until the first
     * ADS_ObserverAttach for this region, by any process. */
    void            *events;
    uint64_t         events_mapped;
#if defined(_WIN32)
    void            *hdr_handle;
    void            *arena_handle;
    void            *events_handle;
#else
    int              hdr_fd;
    int              arena_fd;
    int              events_fd;
#endif
    /* ── Process-local safety, guarded by the region table's own lock
     * (_table_lock in ads_region.c) -- NOT the same thing as hdr->refcount
     * above, which is a CROSS-PROCESS count of who's attached to the
     * shared memory itself. This one is about a single process's threads:
     * previously, ads_region_get() handed back this ADSRegion* with zero
     * protection against a DIFFERENT thread in the SAME process calling
     * ADS_Destroy() concurrently, munmap-ing and free()-ing this exact
     * struct while the first thread was still mid-dereference inside it
     * (e.g. partway through ads_dispatch_send). That's a real
     * use-after-free, not a theoretical one -- fixed by ads_region_acquire
     * / ads_region_release below, which track how many threads are
     * currently "inside" a region so destroy() can defer the actual
     * teardown until the last one leaves, instead of assuming it's the
     * only thing touching r. */
    int              local_refcount;
    int              closing;      /* destroy() ran while local_refcount>0;
                                       the thread that brings it to 0 does
                                       the actual teardown */
    int              lease_slot;   /* index into hdr->attach_lease this
                                       process claimed at create/attach time */
} ADSRegion;

/* ── Region Manager (ads_region.c) ───────────────────────────────────── */
ADSRegion *ads_region_acquire(int64_t id);        /* NULL if not open or
                                                       being destroyed; MUST
                                                       be paired with
                                                       ads_region_release */
void       ads_region_release(ADSRegion *r);
int        ads_region_create(int64_t id, ADSAllocMode mode, uint64_t size_bytes, ADSRegion **out);
int        ads_region_attach(int64_t id, ADSRegion **out); /* join an EXISTING
    region; ADS_ERR_NOT_FOUND if none exists, ADS_ERR_TOO_MANY_ATTACHMENTS
    if its lease table is full */
int        ads_region_destroy(int64_t id);
int        ads_region_sweep_dead_attachments(ADSRegion *r, uint64_t timeout_ns);
int        ads_region_attachment_count(ADSRegion *r);
void      *ads_region_arena_ptr(ADSRegion *r);    /* current arena base     */
int        ads_region_arena_ensure(ADSRegion *r, uint64_t min_size); /* grow */
int        ads_region_ensure_events(ADSRegion *r, uint64_t capacity_hint);

/* ── Synchronizer (ads_synchronizer.c) ───────────────────────────────── */
void ads_lock(ADSRegionHeader *h);
void ads_unlock(ADSRegionHeader *h);

/* ── State Table (ads_state_table.c) ─────────────────────────────────── */
static inline int ads_addr_idx(uint8_t dbid, uint8_t drid) { return (int)dbid * ADS_DIM + drid; }
uint8_t ads_st_get(ADSRegionHeader *h, uint8_t dbid, uint8_t drid);
void    ads_st_set(ADSRegionHeader *h, uint8_t dbid, uint8_t drid, uint8_t v);
int     ads_st_is_free(uint8_t v);

/* ── Allocator (ads_allocator.c) ─────────────────────────────────────── */
int64_t ads_arena_alloc(ADSRegion *r, uint32_t len);   /* returns offset, or -1 */
void    ads_arena_free(ADSRegion *r, uint64_t offset, uint32_t len);

/* ── Dispatcher (ads_dispatcher.c) ───────────────────────────────────── */
int32_t ads_dispatch_send(ADSRegion *r, uint8_t to, uint8_t from, uint8_t dbid, uint8_t drid,
                           const char *verb, const char *fn, const char *type, const char *key,
                           const void *value, uint32_t value_len);
int     ads_dispatch_receive(ADSRegion *r, uint8_t dbid, uint8_t drid, ADSMessage *out, int consume);
int     ads_dispatch_receive_by_key(ADSRegion *r, const char *key, ADSMessage *out);
int     ads_dispatch_peek_by_key(ADSRegion *r, const char *key, ADSMessage *out);
int     ads_dispatch_receive_by_key_filtered(ADSRegion *r, const char *key,
                                              const char *verb_filter, const char *fn_prefix,
                                              ADSMessage *out);
int     ads_dispatch_peek_by_key_filtered(ADSRegion *r, const char *key,
                                           const char *verb_filter, const char *fn_prefix,
                                           ADSMessage *out);
int     ads_dispatch_receive_by_to(ADSRegion *r, int16_t to_filter, ADSMessage *out);
int     ads_dispatch_peek_by_to(ADSRegion *r, int16_t to_filter, ADSMessage *out);
int     ads_dispatch_ping(ADSRegion *r, uint8_t dbid, uint8_t drid);
int     ads_dispatch_pong(ADSRegion *r, uint8_t dbid, uint8_t drid);
int     ads_dispatch_reserve_range(ADSRegion *r, uint8_t dbid, uint8_t drid_start, uint8_t drid_end, uint8_t owner);
int     ads_dispatch_release_range(ADSRegion *r, uint8_t dbid, uint8_t drid_start, uint8_t drid_end, uint8_t owner);
void    ads_dispatch_free_list_init(ADSRegionHeader *h); /* builds the per-DBID free chains on a fresh region */
int     ads_dispatch_force_release_range(ADSRegion *r, uint8_t dbid, uint8_t drid_start, uint8_t drid_end);
int     ads_dispatch_get_reservation_age(ADSRegion *r, uint8_t dbid, uint8_t drid, uint64_t *age_ns_out);
int     ads_dispatch_get_owner(ADSRegion *r, uint8_t dbid, uint8_t drid, int16_t *owner_out);
int     ads_dispatch_sweep_reservations(ADSRegion *r, uint64_t timeout_ns);
uint32_t ads_dispatch_get_dbid_generation(ADSRegion *r, uint8_t dbid);
int     ads_dispatch_mark_error(ADSRegion *r, uint8_t dbid, uint8_t drid);
int     ads_dispatch_mark_clean(ADSRegion *r, uint8_t dbid, uint8_t drid);
int     ads_dispatch_sweep(ADSRegion *r);
int     ads_dispatch_check_timeouts(ADSRegion *r, uint64_t timeout_ns);

int      ads_dispatch_observer_attach(ADSRegion *r, uint64_t capacity_hint);
int      ads_dispatch_observer_detach(ADSRegion *r);
int      ads_dispatch_observer_get_capacity(ADSRegion *r, uint64_t *capacity_out);
int      ads_dispatch_observer_read_events(ADSRegion *r, uint64_t after_seq,
                                            ADSEvent *out, int max_events,
                                            uint64_t *dropped_out);

uint64_t ads_now_ns(void);

/* FNV-1a hash of the actual compiled layout: sizeof/offsetof of every
 * ADSRegionHeader member, sizeof of every struct that crosses a process or
 * language boundary, the array-dimension constants, and pointer size.
 * Identical for two builds iff their shared-memory layouts are identical. */
uint64_t ads_layout_fingerprint(void);

#endif /* ADS_INTERNAL_H */
