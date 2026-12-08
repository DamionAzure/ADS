/* ══════════════════════════════════════════════════════════════════════════
 * ads.h — Public C ABI for ADS / ADF (Agnostic Data Space / Agnostic Data
 *         Format), v2.
 *
 * This is a STANDALONE library. It has no dependency on any language
 * runtime. Anything that can load a .dll / .so and call a C function
 * can be a participant: C, Python (via ctypes/cffi), Rust, Go, Java,
 * whatever.
 *
 * Build as a shared library (see CMakeLists.txt):
 *   libads.so   (Linux/macOS)
 *   ads.dll     (Windows)
 *
 * Every symbol below is the entire surface area. Nothing else is public.
 * ══════════════════════════════════════════════════════════════════════════
 */
#ifndef ADS_H
#define ADS_H

#include <stdint.h>
#include <stddef.h>

#if defined(_WIN32)
  #ifdef ADS_BUILD_DLL
    #define ADS_API __declspec(dllexport)
  #else
    #define ADS_API __declspec(dllimport)
  #endif
  #define ADS_CALL __cdecl
#else
  #define ADS_API __attribute__((visibility("default")))
  #define ADS_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ── Allocation modes for ADS_Create ─────────────────────────────────────
 * The 65536-address State Table + slot table is ALWAYS fixed-size
 * (256 x 256 addresses, 1:1 with physical slots — see spec.md). What these
 * modes control is the OVERFLOW ARENA: the side buffer that holds Value
 * data too big to fit inline in a slot's 398-byte Value field.
 *
 *   ADS_MODE_STATIC  — arena is `size_bytes`, allocated once, never grows.
 *                       Sends whose overflow would exceed it are rejected.
 *                       Reserves exactly `size_bytes` of virtual address
 *                       space (not the full platform ceiling below).
 *   ADS_MODE_DYNAMIC — no size given (pass size_bytes = 0). Arena starts
 *                       small and grows on demand, up to ADS_DYNAMIC_MAX
 *                       (1GB on POSIX, capped further by the platform
 *                       ceiling below on Windows) — a deliberate, much
 *                       smaller default than the absolute platform
 *                       ceiling, precisely because this mode never gets
 *                       told a number: growing all the way to that
 *                       ceiling just because nobody specified otherwise
 *                       would let an unexpectedly heavy overflow-value
 *                       workload silently commit real, resident memory
 *                       far beyond what any reasonable default should
 *                       allow. If you genuinely need more than 1GB of
 *                       overflow-value capacity, say so explicitly via
 *                       ADS_MODE_AUTO's own `size_bytes` ceiling instead
 *                       of relying on DYNAMIC's silence to mean
 *                       "unlimited." NOT "unbounded aside from system
 *                       memory" either way — real memory availability
 *                       was never actually the limiting factor here; the
 *                       reserved virtual address space always was.
 *   ADS_MODE_AUTO    — `size_bytes` is a CEILING, not an up-front
 *                       allocation. Arena starts small, grows on demand
 *                       like DYNAMIC, but stops and rejects once it would
 *                       exceed the ceiling. Bounded only by the absolute
 *                       platform ceiling below (NOT by DYNAMIC's smaller
 *                       1GB default) — this is exactly the mode to use
 *                       for an explicit, larger-than-1GB overflow
 *                       capacity. Reserves exactly `size_bytes` of
 *                       virtual address space, same as STATIC.
 * ────────────────────────────────────────────────────────────────────── */
typedef enum {
    ADS_MODE_STATIC  = 0,
    ADS_MODE_DYNAMIC = 1,
    ADS_MODE_AUTO    = 2
} ADSAllocMode;

/* ── Error codes ──────────────────────────────────────────────────────── */
#define ADS_OK               0
#define ADS_ERR_MAP          -1   /* couldn't create/attach the shm region */
#define ADS_ERR_NOT_FOUND    -2   /* no region with that id is open        */
#define ADS_ERR_FULL         -3   /* no free DBID:DRID address available   */
#define ADS_ERR_INVALID_ADDR -4   /* address occupied, or malformed args   */
#define ADS_ERR_ARENA_FULL   -5   /* overflow value didn't fit / cap hit   */
#define ADS_ERR_EMPTY        -6   /* receive found nothing matching        */
#define ADS_ERR_ARGS         -7   /* bad argument (NULL where required...) */
#define ADS_ERR_ALREADY_EXISTS -8 /* ADS_Create on an id that's still alive;
                                      use ADS_Attach to join it instead     */
#define ADS_ERR_TOO_MANY_ATTACHMENTS -9 /* the region's attachment-lease
    table (ADS_MAX_ATTACHMENTS holders) is full -- likely a build-up of
    dead/crashed processes that never got reaped; call
    ADS_SweepDeadAttachments and retry                                     */
#define ADS_ERR_VERSION_MISMATCH    -10 /* attaching process's build of
    this library doesn't match the ABI version the region was created
    with (or the mapped bytes aren't a valid ADS region at all -- both
    fail this same way). There is no cross-version compatibility story
    for the shared-memory layout itself -- every process attached to one
    region must be built against the same ads.h/ads_internal.h. This
    error means don't proceed: a same-name shm object existing is not
    the same thing as it being a compatible region.                      */

/* ── A received message, fully materialized for the caller ──────────────
 * `value` is a copy the caller owns and must release with ADS_FreeMessage.
 * If the original send was inline (<=400B), this is a straight copy of the
 * slot's Value bytes. If it overflowed to the arena, ADS transparently
 * copies the real (larger) payload out for you — the caller never has to
 * know or care that indirection happened on the wire.
 *
 * type/key: 12+36 = the same 48-byte budget as before (was 24/24). `type`
 * is meant to be a short primitive-type tag ("uint8", "Bool", "Float64",
 * "String") for the receiving translator to type-match on -- 12 bytes
 * covers every built-in tag with room to spare. `key` is the variable
 * name, not "name", specifically because "name" collides with too many
 * other things in most languages/contexts -- it gets the extra room
 * since identifiers run longer than type tags do.                        */
typedef struct {
    uint8_t   to, from, dbid, drid;
    char      verb[20];
    char      fn[40];
    char      type[12];
    char      key[36];
    void     *value;
    uint32_t  value_len;
} ADSMessage;

/* ── Region lifecycle ─────────────────────────────────────────────────── */

/* ADS_Create(id, mode, size_bytes)
 *   ADS_CREATE(id, allocation_mode, size) — e.g.
 *     ADS_Create(573,     ADS_MODE_STATIC,  5*1024*1024);   // 5mb
 *     ADS_Create(3415232, ADS_MODE_DYNAMIC, 0);             // no size
 *     ADS_Create(31,      ADS_MODE_AUTO,    6*1024*1024);   // 6mb ceiling
 *
 * No ADS is ever spawned implicitly — this is the ONLY way a region comes
 * into existence. There is no "ADS 0 auto-created on first send" anymore;
 * every id must be explicitly ADS_Create'd before use.
 *
 * ADS_Create is CREATE-ONLY: the first caller to actually create the id
 * owns it and defines its mode/size. Anyone else — any other process on
 * the machine — calling ADS_Create for that same id WHILE IT'S STILL
 * ALIVE gets ADS_ERR_ALREADY_EXISTS back; they don't silently attach with
 * different/ignored parameters. Once every process that touched the id
 * has called ADS_Destroy on it (the last one releases it), the id is
 * free again and a fresh ADS_Create for it will succeed as brand new.
 * (Calling ADS_Create again from the SAME process that already holds the
 * id is a harmless no-op — you get your existing handle back — since
 * that's not a second creator, just the same owner asking again.)
 *
 * Everyone who ISN'T the creator — i.e. every other participant that
 * wants to Send/Receive on this id — calls ADS_Attach instead. See below.
 *
 * Returns ADS_OK, ADS_ERR_ALREADY_EXISTS, or another negative ADS_ERR_*
 * code on failure.                                                       */
ADS_API int ADS_CALL ADS_Create(int64_t id, ADSAllocMode mode, uint64_t size_bytes);

/* ADS_Attach(id) — join a region that already exists (created by anyone,
 * in this process or another, via ADS_Create). Never creates one itself:
 * returns ADS_ERR_NOT_FOUND if `id` doesn't exist yet -- which also covers
 * "its creator is still initializing it": ADS_Create makes the shared memory
 * visible a moment before it finishes setting it up, and an Attach in that
 * window returns NOT_FOUND (a transient state), not VERSION_MISMATCH (a
 * permanent one). So `while (ADS_Attach(id) == ADS_ERR_NOT_FOUND) sleep();`
 * is the correct, race-free way to wait for a region. Safe to call
 * repeatedly/idempotently, including by the creator itself. This is how
 * every participant other than the original creator gets access to
 * Send/Receive on an id — e.g. a Python process creates ADS 573, then a
 * Java process calls ADS_Attach(573) to join it before sending/receiving.
 * Each attachment is a LEASE, not a permanent hold — see
 * ADS_SweepDeadAttachments below for what that means and why.
 * Returns ADS_OK, ADS_ERR_NOT_FOUND (id doesn't exist yet),
 * ADS_ERR_VERSION_MISMATCH (a region with this id exists, but was
 * created by a build of this library with an incompatible shared-memory
 * layout -- see that error code's own doc; there is no cross-version
 * compatibility for this layout, every attached process must be built
 * from the same ads.h/ads_internal.h), or ADS_ERR_TOO_MANY_ATTACHMENTS
 * (the region's attachment-lease table is full, likely from unreaped
 * dead processes — call ADS_SweepDeadAttachments and retry).            */
ADS_API int ADS_CALL ADS_Attach(int64_t id);

/* Detach + release a region. Safe to call even if other processes still
 * have it mapped — this only affects the caller's handle/refcount; the
 * underlying shm segment is only unlinked once every process that ever
 * called ADS_Create/ADS_Attach on this id has called ADS_Destroy too
 * (last one out actually frees it — see ADS_Create above for what that
 * unlocks: the id becomes available for a brand new ADS_Create again). */
ADS_API int ADS_CALL ADS_Destroy(int64_t id);

/* ── Send / Receive ───────────────────────────────────────────────────── */

/* ADS_Send — writes one message into region `id`.
 *   to/from     : 0..255 participant ids. 0 is a fully
 *                 valid address on both sides — the old 000-ban is lifted.
 *   dbid/drid   : explicit 0..255 address, OR both 0 to auto-assign the
 *                 next FREE address (batching behavior, see spec.md).
 *   verb/fn/type : at most 19 / 39 / 11 characters (fields are 20 / 40 / 12
 *                 bytes with NUL). Longer input is truncated (cosmetic).
 *   key         : at most 35 characters stored as-is. A LONGER key is mapped
 *                 to a deterministic short form -- first 18 chars + '~' + 16
 *                 hex digits of a 64-bit hash of the whole name -- on Send AND
 *                 on every ADS_*ByKey lookup, so a long name always finds
 *                 itself and two different long names do not collide. The key
 *                 you receive is that short form; carry the full name in the
 *                 value if the receiver needs it. `key` is what
 *                 ADS_ReceiveByKey matches against (e.g. "Var1").
 *   value/len   : raw bytes, any length. <=398 bytes stored inline in the
 *                 slot; >398 bytes is transparently spilled to the
 *                 region's overflow arena and the slot holds a reference.
 * Returns the address used, packed as (dbid << 8) | drid, on success
 * (always >= 0 since 0:0 is never a valid used address), or a negative
 * ADS_ERR_* code on failure.                                             */
ADS_API int32_t ADS_CALL ADS_Send(int64_t id,
                                   uint8_t to, uint8_t from,
                                   uint8_t dbid, uint8_t drid,
                                   const char *verb, const char *fn,
                                   const char *type, const char *key,
                                   const void *value, uint32_t value_len);

/* ADS_Receive — O(1) receive by explicit address.
 *   ADS.Receive(msg, 001)  ->  ADS_Receive(handle, 0, 1, &msg)
 * (DBID defaults to 0 if the caller only tracks a flat DRID space; pass
 * the real dbid when you have one). Only returns COMPLETE messages —
 * OCCUPIED-but-not-yet-COMPLETE addresses read as ADS_ERR_EMPTY.
 * Consumes (frees) the slot on success unless it's flagged for retention
 * — see ADS_Peek for a non-consuming read.                               */
ADS_API int ADS_CALL ADS_Receive(int64_t id, uint8_t dbid, uint8_t drid, ADSMessage *out);

/* Non-consuming version of ADS_Receive — reads without clearing state.
 * Useful for polling something you expect to Ping/Timeout later. */
ADS_API int ADS_CALL ADS_Peek(int64_t id, uint8_t dbid, uint8_t drid, ADSMessage *out);

/* ADS_ReceiveByKey — O(1) average (hash-bucket indexed: see
 * ads_dispatcher.c's key_bucket_head/key_chain_next/key_chain_prev and
 * ads_internal.h's doc comment on them) for the first OCCUPIED+COMPLETE
 * slot whose Key field matches (case-sensitive, exact match). Consumes
 * on success.
 *   ADS.Receive(msg, 'Var1')  ->  ADS_ReceiveByKey(handle, "Var1", &msg)
 * Was an O(65536) linear scan in an earlier version of this library;
 * benchmarked ~0.84ms/call before the index existed vs. ~0.0001ms/call
 * after, on a near-full (65,000/65,536) region — this comment is the
 * only thing that hadn't caught up until now.                          */
ADS_API int ADS_CALL ADS_ReceiveByKey(int64_t id, const char *key, ADSMessage *out);

/* Non-consuming version of ADS_ReceiveByKey. Added alongside the filtered
 * variants below — previously there was no native by-key peek at all, so
 * callers needing one (e.g. a struct reassembler) emulated it with
 * a receive followed by an explicit-address re-Send back to the same
 * slot. That works but isn't atomic: there's a real window between the
 * two calls where the message is genuinely gone from the region. This is
 * one lock, read-only, no window. */
ADS_API int ADS_CALL ADS_PeekByKey(int64_t id, const char *key, ADSMessage *out);

/* ADS_ReceiveByKey/ADS_PeekByKey narrowed by two optional extra filters,
 * for callers where more than one occupied slot can legitimately share
 * the same Key and only some of them are actually wanted:
 *   verb_filter : if non-NULL, only a slot whose Verb field exactly
 *                 matches is eligible (NULL = any verb)
 *   fn_prefix   : if non-NULL, only a slot whose Fn field STARTS WITH
 *                 this string is eligible (NULL = any fn)
 * A slot that matches Key but fails either filter is left completely
 * untouched and the scan keeps looking, instead of stopping on it. This
 * is what makes it safe for a caller to put several logically-different
 * kinds of message under one shared Key (so they're discoverable by that
 * key at all) without a slot meant for someone else blocking every other
 * lookup under that same key until it happens to get consumed by
 * whoever it's actually for.
 *
 * Motivating case: a struct wire convention puts a struct's
 * header AND every field chunk under one shared Key (the struct's name,
 * the only value a receiver knows in advance) — verb_filter picks out
 * "the header" vs. "a field chunk" specifically, and fn_prefix (used as
 * a batch-id prefix on field chunks) picks out which SPECIFIC struct
 * instance's fields to read when more than one same-named struct is in
 * flight concurrently. Neither filter is ADS-specific machinery beyond
 * "match this slot field" — nothing here knows what a "struct" is.     */
ADS_API int ADS_CALL ADS_ReceiveByKeyFiltered(int64_t id, const char *key,
                                               const char *verb_filter, const char *fn_prefix,
                                               ADSMessage *out);
ADS_API int ADS_CALL ADS_PeekByKeyFiltered(int64_t id, const char *key,
                                            const char *verb_filter, const char *fn_prefix,
                                            ADSMessage *out);

/* ADS_ReceiveByTo — O(1) average for the next COMPLETE message addressed
 * to `to_filter` (0..255, hash-bucket indexed same as ByKey above), or
 * any participant if to_filter < 0 (wildcard -- indexed separately, via
 * a single global ready list threading every OCCUPIED+COMPLETE address
 * region-wide; see ads_internal.h's doc comment on ready_head). This
 * replaces the old default-mailbox polling loop. Was an O(65536) linear
 * scan for both the targeted and wildcard cases in earlier versions of
 * this library. */
ADS_API int ADS_CALL ADS_ReceiveByTo(int64_t id, int16_t to_filter, ADSMessage *out);

/* Non-consuming version of ADS_ReceiveByTo — same rationale and same
 * fix as ADS_PeekByKey above. */
ADS_API int ADS_CALL ADS_PeekByTo(int64_t id, int16_t to_filter, ADSMessage *out);

/* Release the heap copy inside an ADSMessage returned by any Receive/Peek
 * call above. Always call this once you're done reading `out->value`.    */
ADS_API void ADS_CALL ADS_FreeMessage(ADSMessage *msg);

/* ── State Table bit flags (read-only introspection) ─────────────────────
 * Exposed so a caller can query raw slot status without a full receive —
 * e.g. a language wanting to know "is this still pending?" without
 * consuming it. Mirrors the 1-byte State Table entry described in spec.md.
 * ────────────────────────────────────────────────────────────────────── */
#define ADS_ST_OCCUPIED       0x80  /* slot holds a live message           */
#define ADS_ST_COMPLETE       0x40  /* fully written, ready to read        */
#define ADS_ST_RESERVED_LOCK  0x20  /* reserved — future per-slot lock     */
#define ADS_ST_PONG           0x10  /* liveness CONFIRMATION -- set by
    ADS_Pong() in reply to a PING, to remove the ambiguity of "did they
    see it" (see ADS_Ping below). Was "reserved — unassigned"; this is
    that future state. */
#define ADS_ST_POINTER        0x08  /* Value field is an arena reference,
                                        not inline data (internal to ADS;
                                        Receive/Peek already resolve it)   */
#define ADS_ST_PING           0x04  /* a ping/notification is pending      */
#define ADS_ST_TIMEOUT        0x02  /* timed out OR errored (same bit) —
                                        always implies COMPLETE            */
#define ADS_ST_CLEAN          0x01  /* marked for the runtime to sweep
                                        back to 0x00 once truly done       */
#define ADS_ST_FREE           0x00  /* completely free                    */

/* Raw state byte at an address, or 0xFF + errno-style negative via return
 * if the region doesn't exist. Out-param keeps the byte itself unambiguous
 * (0x00 FREE is a legitimate value, can't be the error sentinel).        */
ADS_API int ADS_CALL ADS_GetState(int64_t id, uint8_t dbid, uint8_t drid, uint8_t *state_out);

/* Explicitly flag an address for a ping notification (sets ADS_ST_PING
 * without touching OCCUPIED/COMPLETE). Consumers can poll ADS_GetState.
 *
 * Ping/Pong are the liveness-check pair for an already-open channel
 * (an address that's OCCUPIED — i.e. mid-conversation, not idle): Ping
 * asks "is the other side actually watching this?", Pong is the
 * confirmation that removes the ambiguity of a ping that went
 * unanswered. Both are just state-byte flags, not real messages — they
 * don't touch `value`, don't require the slot to be free first, and can
 * be set/re-set as many times as you like without disturbing whatever
 * SEND is still sitting in that slot waiting to be received. That's the
 * deliberate difference from SEND/ACK: an address carries exactly one
 * SEND and one ACK per conversation (each is real data, consumed via
 * ADS_Receive), but any number of PING/PONG round trips on top of that,
 * since they're just liveness noise layered over the same seat. If a
 * process needs to send its OWN data back rather than just confirm it's
 * alive, that's a second, independent SEND on a *different* address —
 * not a reply crammed into this one. */
ADS_API int ADS_CALL ADS_Ping(int64_t id, uint8_t dbid, uint8_t drid);

/* The reply to ADS_Ping — sets ADS_ST_PONG the same way ADS_Ping sets
 * ADS_ST_PING (requires the address to already be OCCUPIED; doesn't
 * touch the message sitting there). See ADS_Ping above for the full
 * Ping/Pong/Send/Ack model. */
ADS_API int ADS_CALL ADS_Pong(int64_t id, uint8_t dbid, uint8_t drid);

/* ── RTP (Reserve To Process) ─────────────────────────────────────────────
 * Claims drid_start..drid_end (inclusive) within `dbid` for `owner` (an
 * arbitrary participant id -- same namespace as the `to`/`from` fields on
 * messages, not a separate identity system). e.g.:
 *   ADS_ReserveRange(2521, 0, 0, 49, playerId);   // DBID 0, seats 0-49
 *
 * This does NOT touch occupancy/state at all -- a reserved address is
 * still FREE until someone actually Sends to it, exactly like an
 * unreserved one. What it DOES do is steer ADS_Send's auto-assign
 * (dbid=drid=0) away from any address reserved to a DIFFERENT
 * participant, so unrelated auto-assigned traffic can never wander into
 * a range you've explicitly claimed -- e.g. reserve a block for one
 * player so the game engine's own auto-assigned messages never
 * accidentally land inside that player's dedicated seats.
 *
 * IMPORTANT: this is NOT an access-control mechanism. It doesn't stop
 * anyone from still EXPLICITLY Sending into a reserved address on
 * purpose -- that's usually exactly what you want, since other
 * participants deliver messages INTO a reserved range; only *automatic*
 * placement avoids it. Consistent with the rest of ADS, which has no
 * access control anywhere else either.
 *
 * This is also a LEASE, not a permanent claim: ADS has no way to know a
 * reservation's owning process died (a participant id isn't an OS
 * process id, and there's no heartbeat mechanism beyond the advisory
 * Ping/Pong bits, which are per-address message flags, not per-
 * participant liveness). So: calling ADS_ReserveRange again on a range
 * you already own RENEWS it (refreshes its lease timestamp) instead of
 * erroring, and whoever drives your periodic housekeeping -- a game
 * server's tick loop, same place you'd already be calling ADS_Sweep /
 * ADS_CheckTimeouts -- should periodically call ADS_SweepReservations to
 * release anything that's gone stale (e.g. a player who disconnected
 * without cleanly calling ADS_ReleaseRange). Pick a renewal cadence and a
 * sweep timeout with real headroom between them (e.g. renew every 5s,
 * sweep anything older than 20-30s) so ordinary jitter or a missed tick
 * doesn't evict a still-alive reservation.
 *
 * All-or-nothing: if ANY address in the range is already reserved to a
 * DIFFERENT owner, the whole call fails with ADS_ERR_ALREADY_EXISTS and
 * nothing in the range changes -- including its lease timestamp.
 * Reserving a range you already fully own (same owner) always succeeds
 * and renews the whole range. To reserve a single address, pass the same
 * value for drid_start and drid_end.
 * Returns ADS_OK, ADS_ERR_ALREADY_EXISTS, ADS_ERR_ARGS (drid_start >
 * drid_end), or ADS_ERR_NOT_FOUND (bad id).                              */
ADS_API int ADS_CALL ADS_ReserveRange(int64_t id, uint8_t dbid,
                                       uint8_t drid_start, uint8_t drid_end,
                                       uint8_t owner);

/* Release whatever part of drid_start..drid_end within `dbid` is
 * currently owned by `owner` -- addresses in the range owned by someone
 * ELSE are left untouched (this only gives back what you actually hold,
 * it's not a forced eviction). Prefer this over waiting for a lease to
 * expire whenever you know a reservation is done (e.g. a player leaving
 * cleanly) -- ADS_SweepReservations is the safety net for when you can't
 * (a crash, a dropped connection), not the primary cleanup path.
 * Returns ADS_OK (even if nothing in the range was actually owned by
 * `owner` -- releasing something you don't hold is a no-op, not an
 * error), ADS_ERR_ARGS, or ADS_ERR_NOT_FOUND.                            */
ADS_API int ADS_CALL ADS_ReleaseRange(int64_t id, uint8_t dbid,
                                       uint8_t drid_start, uint8_t drid_end,
                                       uint8_t owner);

/* Like ADS_ReleaseRange, but releases whatever's actually reserved in
 * drid_start..drid_end within `dbid` regardless of owner -- no owner
 * check at all. For when you already know (from your own connection
 * tracking, a disconnect event, anything outside ADS) that whoever holds
 * a reservation is gone, and don't want to wait out ADS_SweepReservations'
 * timeout to get the range back. This does NOT give ADS any new way to
 * detect a dead owner on its own -- see the RTP doc above and
 * ADS_AUDIT.md item #3 for why that's inherently out of scope for a
 * shared-memory library -- it just lets a caller act immediately on
 * liveness information it already has from elsewhere.
 * Returns the number of addresses released (>= 0, possibly 0 if nothing
 * in the range was reserved to begin with), ADS_ERR_ARGS, or
 * ADS_ERR_NOT_FOUND.                                                     */
ADS_API int ADS_CALL ADS_ForceReleaseRange(int64_t id, uint8_t dbid,
                                            uint8_t drid_start, uint8_t drid_end);

/* Who owns this address right now, if anyone. *owner_out is set to -1 if
 * unreserved. Returns ADS_OK or ADS_ERR_NOT_FOUND.                       */
ADS_API int ADS_CALL ADS_GetOwner(int64_t id, uint8_t dbid, uint8_t drid,
                                   int16_t *owner_out);

/* How long (in nanoseconds) since this address's reservation was last
 * renewed via ADS_ReserveRange -- lets a caller build its own liveness
 * policy on top of the raw lease age (e.g. escalating warnings before
 * eventually calling ADS_ForceReleaseRange) instead of only having
 * ADS_SweepReservations' single global timeout to work with.
 * Returns ADS_OK, ADS_ERR_INVALID_ADDR (address isn't currently
 * reserved), ADS_ERR_ARGS (age_ns_out is NULL), or ADS_ERR_NOT_FOUND.    */
ADS_API int ADS_CALL ADS_GetReservationAge(int64_t id, uint8_t dbid, uint8_t drid,
                                            uint64_t *age_ns_out);

/* The lease side of RTP: releases every reservation anywhere in the
 * region whose owner hasn't renewed it (via ADS_ReserveRange) within the
 * last `timeout_ns` -- e.g. a player's client crashed or lost its
 * connection without a clean ADS_ReleaseRange. Call this periodically
 * from whatever already drives your housekeeping (same place as
 * ADS_Sweep/ADS_CheckTimeouts); it is NOT automatic and ADS spawns no
 * background threads of its own anywhere. Only ever touches ownership
 * metadata, never message/slot data -- safe to call as often as you like
 * without any risk to real traffic. O(k) in the number of actually-
 * reserved addresses (indexed via a global reserved-address list, same
 * pattern as ADS_ReceiveByKey/ByTo's indexes above), not always
 * O(65536) -- reservations are typically sparse, so this scales with
 * real usage rather than region size.
 * Returns the number of addresses released (>= 0), or a negative
 * ADS_ERR_* code (e.g. ADS_ERR_NOT_FOUND for a bad id).                  */
ADS_API int ADS_CALL ADS_SweepReservations(int64_t id, uint64_t timeout_ns);

/* The same lease idea, one level up: a whole ADS_Create/ADS_Attach
 * attachment to a region is ALSO just a lease now, not a permanent hold.
 * Every successful call against an id (Send, Receive, Ping, anything)
 * automatically renews the CALLING PROCESS's own attachment -- using the
 * region at all is proof of life, so there's no separate heartbeat call
 * to remember. This closes the gap where a process that crashed or was
 * killed without calling ADS_Destroy would otherwise hold the id open
 * forever (and on POSIX, leak its shm segment forever too).
 *
 * Call ADS_SweepDeadAttachments periodically (same place you'd already
 * call ADS_Sweep/ADS_CheckTimeouts/ADS_SweepReservations) to reclaim any
 * attachment nobody's renewed within `timeout_ns`. This never tears down
 * the region itself while you or anyone else is still actively attached
 * -- it only reclaims OTHER processes' stale slots, freeing them up for
 * new attachments; the actual "last one out unlinks the shm" logic in
 * ADS_Destroy is unaffected and still requires every real attachment
 * (including yours) to actually detach.
 * Returns the number of stale attachments reclaimed (>= 0), or a
 * negative ADS_ERR_* code.                                               */
ADS_API int ADS_CALL ADS_SweepDeadAttachments(int64_t id, uint64_t timeout_ns);

/* How many processes currently hold an active (non-expired-and-swept)
 * attachment to this region. Diagnostic/monitoring use -- e.g. to notice
 * a region accumulating dead attachments faster than you're sweeping
 * them. Returns ADS_OK or ADS_ERR_NOT_FOUND.                             */
ADS_API int ADS_CALL ADS_GetAttachmentCount(int64_t id, int *count_out);

/* Snapshot of how many times `dbid` has been claimed by a fresh
 * auto-assigned batch (see the dbid_generation comment in
 * ads_internal.h -- conceptually the same idea, just exposed here).
 * Intended use: before reading a multi-chunk batch that shares one DBID
 * (e.g. a struct's header + field slots), snapshot this value; after
 * finishing, read it again. If it changed, some OTHER fresh batch
 * claimed this DBID while you were reading, meaning your assembled
 * result may contain a mix of two unrelated batches and should be
 * discarded, not trusted. This is a read-only detection signal, not a
 * lock -- it doesn't prevent the reuse or block anything.
 * Returns ADS_OK or ADS_ERR_NOT_FOUND.                                    */
ADS_API int ADS_CALL ADS_GetDbidGeneration(int64_t id, uint8_t dbid, uint32_t *gen_out);

/* Sweep pass: for every address flagged CLEAN (bit0) whose message is
 * COMPLETE or TIMEOUT, this reclaims the slot (frees any arena block,
 * resets the state byte to 0x00 FREE). Call periodically from whichever
 * side owns cleanup (usually the Dispatcher's background loop, but any
 * caller may drive it manually too). Returns the number of addresses
 * reclaimed.                                                             */
ADS_API int ADS_CALL ADS_Sweep(int64_t id);

/* Timeout pass: any OCCUPIED address that has been non-COMPLETE for
 * longer than `timeout_ns` gets ADS_ST_TIMEOUT | ADS_ST_COMPLETE set
 * (timeout always implies completed, per spec). Returns the number of
 * addresses newly marked. Internal per-slot timestamps are bookkeeping
 * outside the 512-byte wire format — see spec.md.                       */
ADS_API int ADS_CALL ADS_CheckTimeouts(int64_t id, uint64_t timeout_ns);

/* Explicitly flag an occurred error at an address (equivalent to a
 * timeout, per spec: "Error is also considered a Timeout"). */
ADS_API int ADS_CALL ADS_MarkError(int64_t id, uint8_t dbid, uint8_t drid);

/* Mark an occupied slot "clean" -- i.e. tell ADS "I'm done with this one,
 * it's safe to sweep away." This is the actual, real fix for a
 * previously-existing gap: ads_dispatch_sweep's documented state machine
 * (occupied -> complete -> [ping|timeout] -> clean -> free) requires
 * ADS_ST_CLEAN before it will reclaim a slot, but before this function
 * existed, NOTHING reachable through this header ever set that bit --
 * meaning ADS_Sweep could not actually reclaim anything through
 * legitimate public-API use, ever, regardless of ADS_CheckTimeouts/
 * ADS_MarkError having already been called. Call this once you've
 * received a message (including via a non-consuming Peek, if you've
 * decided you don't need the slot kept around) or decided a timed-out
 * message is fine to let go of; a subsequent ADS_Sweep will then
 * actually reclaim it. Requires the slot be OCCUPIED (same requirement
 * ADS_MarkError has) — does NOT also require COMPLETE/TIMEOUT already be
 * set; ads_dispatch_sweep's own gate is what enforces that combination
 * before actually reclaiming anything, this function doesn't need to
 * duplicate that check. */
ADS_API int ADS_CALL ADS_MarkClean(int64_t id, uint8_t dbid, uint8_t drid);

/* ══════════════════════════════════════════════════════════════════════
 * Observer subsystem — for building a Wireshark-like capture/debugging
 * tool over ADS traffic, not for normal participant-to-participant
 * messaging (nothing about ADS_Send/ADS_Receive/etc. above changes or
 * depends on this at all).
 *
 * DESIGN PRINCIPLE: capture EVENTS, not raw data. Every event record is
 * a fixed size regardless of the real message's size — no variable-
 * length allocation and no unbounded copy on the hot path just because
 * an observer happens to be attached. A message's value is captured up
 * to ADS_EVENT_SNAPLEN bytes (a "snap length", the same idea tcpdump/
 * Wireshark use): the event still always reports the value's TRUE
 * length, but only the first ADS_EVENT_SNAPLEN bytes are actually
 * copied into the event. ADS_EVENT_SNAPLEN is deliberately set to
 * ADS_VALUE_MAX (see ads_internal.h) — the maximum size of an INLINE
 * (non-arena) value — so this captures every ordinary small message
 * (ints, strings, struct fields: the overwhelming majority of real ADS
 * traffic) in full, every time, and only truncates the rare large,
 * arena-backed value.
 *
 * COST WITH NO OBSERVERS ATTACHED: one integer compare per Send/Receive/
 * reclaim (checking a region-wide observer count), already inside the
 * same lock every one of those operations already takes. Nothing else
 * — no ring buffer write, no value copy, no allocation.
 *
 * COST WITH AN OBSERVER ATTACHED: one fixed-size struct write into a
 * ring buffer (a separate, lazily-created shared-memory segment — NOT
 * part of the always-present region header, so a region that's never
 * observed never pays for it), still under the same lock. The event
 * ring is fixed-capacity; a slow-reading observer can fall behind and
 * lose old events to being overwritten — ADS_ObserverReadEvents reports
 * this via `dropped_out` rather than silently presenting a gappy log as
 * complete, the same way capture tools report dropped packets.
 * ══════════════════════════════════════════════════════════════════════ */

typedef enum {
    ADS_EVENT_SEND      = 1,  /* a message was successfully written       */
    ADS_EVENT_CONSUMED  = 2,  /* a message was received (destructive)     */
    ADS_EVENT_RECLAIMED = 3,  /* freed without ever being consumed (e.g.
                                 a timeout swept away, never delivered —
                                 a real signal for "this never arrived",
                                 not just noise)                          */
} ADSEventKind;

#define ADS_EVENT_SNAPLEN 398  /* == ADS_VALUE_MAX; see design note above */
#define ADS_EVENT_RING_DEFAULT_CAPACITY 65536  /* used if capacity_hint==0 --
    was 8192 until real sustained-traffic testing (multiple concurrent
    senders, no artificial throttling) showed 8192 draining in ~5
    seconds at realistic event rates; 65536 (~34MB of ADSEvent structs)
    buys meaningfully more slack against normal polling gaps (a
    reader's own scheduling jitter, a momentarily backgrounded process,
    etc.) without being reckless about memory for what's fundamentally
    a debugging/observability feature, not the hot-path arena. Still
    just a default -- pass a real capacity_hint if you know your
    traffic rate and want to size deliberately. */

typedef struct {
    uint64_t seq;               /* monotonic per-region sequence number   */
    int64_t  ts_ns;             /* capture time                           */
    uint8_t  kind;              /* an ADSEventKind value                  */
    uint8_t  to, from, dbid, drid;
    char     verb[20];
    char     fn[40];
    char     type[12];
    char     key[36];
    uint32_t value_len;         /* the value's TRUE length                */
    uint32_t captured_len;      /* how much of value[] below is valid --
                                    <= value_len, <= ADS_EVENT_SNAPLEN.
                                    captured_len < value_len means this
                                    event was truncated (snaplen hit).    */
    /* Correlates a CONSUMED or RECLAIMED event back to the SEND event of
     * the exact same message instance:
     *   - on a SEND event, send_seq == seq (self-reference — the event
     *     IS the send).
     *   - on a CONSUMED/RECLAIMED event, send_seq is the `seq` of the
     *     SEND event that put the just-consumed/reclaimed message into
     *     this slot.
     *   - ADS_EVENT_SEND_SEQ_UNKNOWN (== UINT64_MAX, never a real seq --
     *     real seq values start at 0 and are only ever assigned to an
     *     actual recorded event) if the corresponding SEND was never
     *     observed (e.g. no observer was attached yet when it happened).
     *
     * WHY THIS MATTERS, explicitly: address, key, and fn are frequently
     * REUSED across many messages in a row (a heartbeat/ping-pong loop
     * sending to the same address every few microseconds is the common
     * case, not an edge case). Pairing a CONSUMED event with "whichever
     * SEND event I happened to see most recently for this address" is
     * NOT a substitute for send_seq and is not reliable: any polling
     * delay, backlog, or dropped/overwritten ring events on the reading
     * side can cause a naive by-address or by-key pairing to attribute
     * one message's CONSUME to a DIFFERENT message's SEND, producing a
     * wrong "latency" that's actually the sum of several real
     * transactions' worth of elapsed time. This is a real, observed
     * failure mode for tooling built against this API before this field
     * existed -- see CHANGELOG. Match CONSUMED.send_seq == SEND.seq
     * instead; it is correct regardless of polling cadence, ring
     * capacity, or backlog. */
    uint64_t send_seq;
    uint8_t  value[ADS_EVENT_SNAPLEN];
} ADSEvent;

#define ADS_EVENT_SEND_SEQ_UNKNOWN UINT64_MAX

/* Attach as an observer to `id`'s traffic. The FIRST successful call for
 * a given region creates its event ring (sized `capacity_hint` events,
 * or ADS_EVENT_RING_DEFAULT_CAPACITY if capacity_hint==0); every
 * subsequent attach (from this or another process) just joins the
 * existing ring — capacity_hint is then advisory only, the ring does not
 * resize once created. Bumps the region's observer count, which is what
 * every Send/Receive/reclaim call gates its event-recording on. Returns
 * ADS_OK or a negative ADS_ERR_* code. */
ADS_API int ADS_CALL ADS_ObserverAttach(int64_t id, uint64_t capacity_hint);

/* Detach — decrements the observer count. Does NOT destroy the event
 * ring itself (another observer may still be reading it, and the ring's
 * segment is torn down along with the region on ADS_Destroy, not before)
 * — this only affects whether Send/Receive/reclaim keep bothering to
 * record anything. Safe to call even if this process never itself
 * called ADS_ObserverAttach (a no-op returning ADS_OK in that case) —
 * mirrors ADS_Detach's idempotency. */
ADS_API int ADS_CALL ADS_ObserverDetach(int64_t id);

/* ADS_ObserverGetCapacity — the event ring's REAL capacity, as opposed
 * to whatever capacity_hint you passed to ADS_ObserverAttach.
 *
 * The ring is created once, lazily, by whichever process's
 * ADS_ObserverAttach happens to run first for a given region --
 * capacity_hint is silently IGNORED on every attach after that first
 * one, with no error and no signal that your hint didn't take effect.
 * Call this after ADS_ObserverAttach if you need to know (and should --
 * a smaller-than-expected ring means you'll see events in
 * ADS_ObserverReadEvents's `dropped` count sooner than your traffic
 * volume would otherwise suggest).
 *
 * Returns ADS_OK with *capacity_out set, or ADS_ERR_NOT_FOUND if no
 * observer has EVER attached to this region (the ring doesn't exist
 * yet -- attach one first, even briefly, before calling this).
 */
ADS_API int ADS_CALL ADS_ObserverGetCapacity(int64_t id, uint64_t *capacity_out);

/* Read events after `after_seq` into caller-allocated `out`, up to
 * `max_events` of them. `after_seq` is the highest `seq` you've already
 * read — pass 0 the first time (a sentinel meaning "I haven't read
 * anything yet, start from whatever's oldest still in the ring", not
 * "resume after the real event whose seq happens to be 0"; event
 * sequence numbers start at 0, so treating it as an ordinary "last
 * seen" value would skip the very first event ever recorded). Returns
 * the number of events actually written to `out` (0 if nothing new yet
 * — not an error), or a negative ADS_ERR_* code.
 *
 * `*dropped_out` (if non-NULL) is set to the number of events that
 * existed after `after_seq` but were already overwritten in the ring
 * before this call could read them — i.e. how far behind this observer
 * has fallen. A nonzero value here means the returned events are NOT a
 * complete record of everything that happened; there's a gap. This is
 * a real, expected possibility for a slow observer against a fast
 * region, not a bug — check it, the way you'd check a capture tool's
 * drop counter.
 *
 * Pass the highest `seq` you've already read back in as `after_seq` on
 * the next call to page through new events as they arrive (polling —
 * there's no push/callback mechanism here). */
ADS_API int ADS_CALL ADS_ObserverReadEvents(int64_t id, uint64_t after_seq,
                                             ADSEvent *out, int max_events,
                                             uint64_t *dropped_out);

/* ── ABI / layout introspection ─────────────────────────────────────────
 * For any binding that mirrors a struct from this header by hand (Python
 * ctypes, Java JNI/FFM, Rust repr(C), ...). The region's own ABI check
 * (ADS_ERR_VERSION_MISMATCH) only protects the shared-memory layout; it
 * cannot see a binding whose copy of ADSEvent has drifted from this one.
 * Compare these at load time and refuse to run on a mismatch -- a stale
 * ADSEvent mirror is not a missing column, it is a buffer overflow,
 * because ADS_ObserverReadEvents writes sizeof(ADSEvent) bytes per event.
 */

/* The ADS_ABI_VERSION this library was built with (region header layout). */
ADS_API uint32_t ADS_CALL ADS_AbiVersion(void);

/* sizeof(ADSEvent) as compiled into this library. */
ADS_API uint32_t ADS_CALL ADS_EventSize(void);

/* sizeof(ADSMessage) / offsetof(ADSMessage, <field>) for field in {"to",
 * "from","dbid","drid","verb","fn","type","key","value","value_len"}.
 * Same hazard as ADSEvent: the library writes an ADSMessage into memory the
 * binding allocated, so a stale mirror (and note `value` is a pointer, so
 * the size differs between 32- and 64-bit builds) overflows that buffer.  */
ADS_API uint32_t ADS_CALL ADS_MessageSize(void);
ADS_API int32_t  ADS_CALL ADS_MessageFieldOffset(const char *field);

/* The shared-memory layout fingerprint this build stamps into every region
 * it creates and demands on attach (see ads_region.c). Two builds that
 * return the same value here can safely share regions. Mostly useful for
 * logging and for tests/abi_golden.h.                                     */
ADS_API uint64_t ADS_CALL ADS_LayoutFingerprint(void);

/* The key ADS stores for `key`: unchanged if <= 35 chars, else the short form
 * (first 18 chars + '~' + 16 hex of a 64-bit hash of the whole name). Writes
 * into `out` (>= 36 bytes) and returns it. Use this to test whether a received
 * m.key is a given long name:  strcmp(m.key, ADS_ShortenKey(name, buf)) == 0.
 * Bindings should call this rather than re-implementing the hash. */
ADS_API const char *ADS_CALL ADS_ShortenKey(const char *key, char out[36]);

/* offsetof(ADSEvent, <field>) for field in {"seq","ts_ns","kind","to",
 * "from","dbid","drid","verb","fn","type","key","value_len","captured_len",
 * "send_seq","value"}. Returns -1 for an unknown name, so a binding that
 * expects a field this library doesn't have finds out immediately. */
ADS_API int32_t ADS_CALL ADS_EventFieldOffset(const char *field);

#ifdef __cplusplus
}
#endif

#endif /* ADS_H */
