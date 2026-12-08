/* ══════════════════════════════════════════════════════════════════════════
 * ads_api.c — the public C ABI surface (ads.h) implemented.
 *
 * This file is deliberately thin: it does argument checking + region
 * lookup, then hands off to ads_region.c (Region Manager / Allocator) or
 * ads_dispatcher.c (Send/Receive/Ping/Sweep/Timeout logic). Nothing here
 * spawns a region on its own — every entry point that isn't ADS_Create
 * fails with ADS_ERR_NOT_FOUND against an id nobody created yet, per
 * spec: "cannot spawn any ADS without any calls, so no unused ADS."
 *
 * Every function below (other than Create/Attach/Destroy themselves) uses
 * ads_region_acquire()/ads_region_release() rather than a raw lookup, so a
 * concurrent ADS_Destroy() on another thread in this process can never
 * free the ADSRegion out from under an operation that's still using it —
 * see the comment on ADSRegion.local_refcount in ads_internal.h for why
 * that was a real, previously-unguarded use-after-free.
 * ══════════════════════════════════════════════════════════════════════════
 */
#include "ads_internal.h"

int ADS_CALL ADS_Create(int64_t id, ADSAllocMode mode, uint64_t size_bytes) {
    if (mode != ADS_MODE_STATIC && mode != ADS_MODE_DYNAMIC && mode != ADS_MODE_AUTO)
        return ADS_ERR_ARGS;
    ADSRegion *r = NULL;
    return ads_region_create(id, mode, size_bytes, &r);
}

int ADS_CALL ADS_Attach(int64_t id) {
    ADSRegion *r = NULL;
    return ads_region_attach(id, &r);
}

int ADS_CALL ADS_Destroy(int64_t id) {
    return ads_region_destroy(id);
}

int32_t ADS_CALL ADS_Send(int64_t id,
                           uint8_t to, uint8_t from,
                           uint8_t dbid, uint8_t drid,
                           const char *verb, const char *fn,
                           const char *type, const char *key,
                           const void *value, uint32_t value_len) {
    char kbuf[36]; if (key) key = ads_key_shorten(key, kbuf);
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int32_t rc = ads_dispatch_send(r, to, from, dbid, drid, verb, fn, type, key, value, value_len);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_Receive(int64_t id, uint8_t dbid, uint8_t drid, ADSMessage *out) {
    if (!out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_receive(r, dbid, drid, out, /*consume=*/1);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_Peek(int64_t id, uint8_t dbid, uint8_t drid, ADSMessage *out) {
    if (!out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_receive(r, dbid, drid, out, /*consume=*/0);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ReceiveByKey(int64_t id, const char *key, ADSMessage *out) {
    if (!out || !key) return ADS_ERR_ARGS;
    char kbuf[36]; key = ads_key_shorten(key, kbuf);
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_receive_by_key(r, key, out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_PeekByKey(int64_t id, const char *key, ADSMessage *out) {
    if (!out || !key) return ADS_ERR_ARGS;
    char kbuf[36]; key = ads_key_shorten(key, kbuf);
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_peek_by_key(r, key, out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ReceiveByKeyFiltered(int64_t id, const char *key,
                                       const char *verb_filter, const char *fn_prefix,
                                       ADSMessage *out) {
    if (!out || !key) return ADS_ERR_ARGS;
    char kbuf[36]; key = ads_key_shorten(key, kbuf);
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_receive_by_key_filtered(r, key, verb_filter, fn_prefix, out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_PeekByKeyFiltered(int64_t id, const char *key,
                                    const char *verb_filter, const char *fn_prefix,
                                    ADSMessage *out) {
    if (!out || !key) return ADS_ERR_ARGS;
    char kbuf[36]; key = ads_key_shorten(key, kbuf);
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_peek_by_key_filtered(r, key, verb_filter, fn_prefix, out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ReceiveByTo(int64_t id, int16_t to_filter, ADSMessage *out) {
    if (!out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_receive_by_to(r, to_filter, out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_PeekByTo(int64_t id, int16_t to_filter, ADSMessage *out) {
    if (!out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_peek_by_to(r, to_filter, out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_GetState(int64_t id, uint8_t dbid, uint8_t drid, uint8_t *state_out) {
    if (!state_out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    *state_out = ads_st_get(r->hdr, dbid, drid);
    ads_region_release(r);
    return ADS_OK;
}

int ADS_CALL ADS_Ping(int64_t id, uint8_t dbid, uint8_t drid) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_ping(r, dbid, drid);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_Pong(int64_t id, uint8_t dbid, uint8_t drid) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_pong(r, dbid, drid);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_MarkError(int64_t id, uint8_t dbid, uint8_t drid) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_mark_error(r, dbid, drid);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_MarkClean(int64_t id, uint8_t dbid, uint8_t drid) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_mark_clean(r, dbid, drid);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_Sweep(int64_t id) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_sweep(r);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_CheckTimeouts(int64_t id, uint64_t timeout_ns) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_check_timeouts(r, timeout_ns);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ReserveRange(int64_t id, uint8_t dbid,
                               uint8_t drid_start, uint8_t drid_end, uint8_t owner) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_reserve_range(r, dbid, drid_start, drid_end, owner);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ReleaseRange(int64_t id, uint8_t dbid,
                               uint8_t drid_start, uint8_t drid_end, uint8_t owner) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_release_range(r, dbid, drid_start, drid_end, owner);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ForceReleaseRange(int64_t id, uint8_t dbid,
                                    uint8_t drid_start, uint8_t drid_end) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_force_release_range(r, dbid, drid_start, drid_end);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_GetReservationAge(int64_t id, uint8_t dbid, uint8_t drid, uint64_t *age_ns_out) {
    if (!age_ns_out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_get_reservation_age(r, dbid, drid, age_ns_out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_GetOwner(int64_t id, uint8_t dbid, uint8_t drid, int16_t *owner_out) {
    if (!owner_out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_get_owner(r, dbid, drid, owner_out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_SweepReservations(int64_t id, uint64_t timeout_ns) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_sweep_reservations(r, timeout_ns);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_SweepDeadAttachments(int64_t id, uint64_t timeout_ns) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_region_sweep_dead_attachments(r, timeout_ns);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_GetAttachmentCount(int64_t id, int *count_out) {
    if (!count_out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    *count_out = ads_region_attachment_count(r);
    ads_region_release(r);
    return ADS_OK;
}

int ADS_CALL ADS_GetDbidGeneration(int64_t id, uint8_t dbid, uint32_t *gen_out) {
    if (!gen_out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    *gen_out = ads_dispatch_get_dbid_generation(r, dbid);
    ads_region_release(r);
    return ADS_OK;
}

int ADS_CALL ADS_ObserverAttach(int64_t id, uint64_t capacity_hint) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_observer_attach(r, capacity_hint);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ObserverDetach(int64_t id) {
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_observer_detach(r);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ObserverGetCapacity(int64_t id, uint64_t *capacity_out) {
    if (!capacity_out) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_observer_get_capacity(r, capacity_out);
    ads_region_release(r);
    return rc;
}

int ADS_CALL ADS_ObserverReadEvents(int64_t id, uint64_t after_seq,
                                     ADSEvent *out, int max_events,
                                     uint64_t *dropped_out) {
    if (!out || max_events <= 0) return ADS_ERR_ARGS;
    ADSRegion *r = ads_region_acquire(id);
    if (!r) return ADS_ERR_NOT_FOUND;
    int rc = ads_dispatch_observer_read_events(r, after_seq, out, max_events, dropped_out);
    ads_region_release(r);
    return rc;
}

/* ── ABI / layout introspection (see ads.h) ─────────────────────────────── */
#include <stddef.h>

uint32_t ADS_CALL ADS_AbiVersion(void) { return ADS_ABI_VERSION; }
uint32_t ADS_CALL ADS_EventSize(void)  { return (uint32_t)sizeof(ADSEvent); }

int32_t ADS_CALL ADS_EventFieldOffset(const char *field) {
    if (!field) return -1;
#define F(name) if (strcmp(field, #name) == 0) return (int32_t)offsetof(ADSEvent, name)
    F(seq); F(ts_ns); F(kind); F(to); F(dbid); F(drid); F(verb); F(fn);
    F(type); F(key); F(value_len); F(captured_len); F(send_seq); F(value);
#undef F
    if (strcmp(field, "from") == 0) return (int32_t)offsetof(ADSEvent, from);
    return -1;
}

uint32_t ADS_CALL ADS_MessageSize(void) { return (uint32_t)sizeof(ADSMessage); }

int32_t ADS_CALL ADS_MessageFieldOffset(const char *field) {
    if (!field) return -1;
#define F(name) if (strcmp(field, #name) == 0) return (int32_t)offsetof(ADSMessage, name)
    F(to); F(dbid); F(drid); F(verb); F(fn); F(type); F(key); F(value); F(value_len);
#undef F
    if (strcmp(field, "from") == 0) return (int32_t)offsetof(ADSMessage, from);
    return -1;
}

uint64_t ADS_CALL ADS_LayoutFingerprint(void) { return ads_layout_fingerprint(); }
const char *ADS_CALL ADS_ShortenKey(const char *key, char out[36]) {
    if (!key || !out) return NULL;
    const char *k = ads_key_shorten(key, out);
    if (k != out) { size_t n = ads_bounded_len(key, 35); memcpy(out, key, n); out[n] = 0; }
    return out;
}

/* Compile-time pins on every struct a binding mirrors by hand. If one of
 * these fires you changed a public layout: bump ADS_ABI_VERSION, update
 * tests/abi_golden.h, and tell every binding author (hand-written ctypes
 * ADSEvent mirrors, JNI structs, ...). */
_Static_assert(sizeof(ADSEvent) == 552, "ADSEvent layout changed (public ABI)");
_Static_assert(sizeof(ADSSlot) == 512, "ADSSlot must be exactly 512 bytes (wire format)");
_Static_assert(sizeof(ADSLeaseSlot) == 64, "ADSLeaseSlot must be one cache line");
_Static_assert(sizeof(void *) != 8 || sizeof(ADSMessage) == 128, "ADSMessage layout changed on LP64/LLP64 (public ABI)");
