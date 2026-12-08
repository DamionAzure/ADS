/* ══════════════════════════════════════════════════════════════════════════
 * ads_region.c — the Region Manager.
 *
 * Owns the lifecycle of every open ADS region (an "ADS_N" in spec terms):
 *   - maps the fixed-size header (State Table + timestamps + slot table,
 *     ~32.56 MB, ALWAYS this size regardless of allocation mode) as a
 *     named OS shared-memory segment so any process/language can attach
 *     to the same region by id.
 *   - maps the overflow arena as a SECOND, separate shared-memory segment
 *     (named "<id>_arena") sized/grown per ADSAllocMode, so growing the
 *     arena never has to relocate the header — every attached process's
 *     pointer to state[]/slots[] stays valid forever.
 *   - keeps a process-local open-region table (id -> ADSRegion*) so
 *     repeated calls against the same id are cheap.
 *
 * No ADS region exists until ADS_Create() is called for it — there is no
 * implicit "region 0" anymore. Nothing spawns without an explicit call.
 *
 * CREATE vs ATTACH: ADS_Create is create-ONLY (first caller wins and
 * defines mode/size; anyone else trying to Create the same still-alive id
 * gets ADS_ERR_ALREADY_EXISTS). Everyone else calls ADS_Attach to join an
 * existing id. This is intentionally single-machine, single-architecture
 * only — the OS-named shared memory primitives (CreateFileMappingA /
 * shm_open) don't cross machines, and the wire format's fixed-width ints
 * assume both sides agree on the host's native endianness. This isn't
 * meant to be a network protocol.
 * ══════════════════════════════════════════════════════════════════════════
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#if !defined(_WIN32)
#include <pthread.h>
#endif
#include <time.h>
#include "ads_internal.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#define ADS_HEADER_SIZE   (sizeof(ADSRegionHeader))
_Static_assert(offsetof(ADSRegionHeader, lock) == 0, "lock must sit at header offset 0");
_Static_assert(offsetof(ADSRegionHeader, magic) == ADS_CACHE_LINE,
               "nothing may share the lock's cache line");
/* Every access to a lease's .ns is a relaxed atomic: renewals happen
 * without the region lock (see ads_region_acquire), so a plain read or
 * write elsewhere would be a data race with them (undefined behavior in
 * C11; ThreadSanitizer flags it). */
#define LEASE_LOAD(p)      __atomic_load_n(&(p), __ATOMIC_RELAXED)
#define LEASE_STORE(p, v)  __atomic_store_n(&(p), (v), __ATOMIC_RELAXED)
_Static_assert(sizeof(ADSLeaseSlot) == ADS_CACHE_LINE, "one lease per cache line");
#define ADS_ARENA_DEFAULT (64 * 1024)          /* initial DYNAMIC/AUTO arena */
#if defined(_WIN32)
#define ADS_ARENA_MAX ((uint64_t)256 * 1024 * 1024)  /* 256MB -- Windows'
    CreateFileMappingA(PAGE_READWRITE) actually commits pagefile space for
    the whole size immediately (no sparse/lazy reserve like POSIX mmap), so
    a 16GB up-front reservation fails on any machine without a matching
    pagefile. 256MB is a safe default ceiling; raise it if you know your
    target machines have the pagefile for more. */
#else
#define ADS_ARENA_MAX ((uint64_t)1 << 34)  /* 16GB reserve ceiling -- POSIX
    sparse mmap costs nothing until touched */
#endif

/* ADS_MODE_DYNAMIC's OWN ceiling -- deliberately much smaller than
 * ADS_ARENA_MAX. ADS_ARENA_MAX is the absolute platform ceiling (how
 * much virtual space a region CAN ever reserve); it is not a sane
 * default for a mode that never asks the caller for a number at all.
 * Growing unboundedly toward the full platform ceiling just because
 * nobody specified otherwise means a workload with heavier overflow-
 * value traffic than expected could silently commit real, resident
 * memory all the way up to 16GB (POSIX) before anyone notices -- DYNAMIC
 * choosing not to specify a cap should mean "give me a safe default,"
 * not "give me the platform maximum." 1GB is a generous default for
 * legitimate usage (most messages are inline and never touch the arena
 * at all -- see ads_allocator.c) while providing a real ceiling against
 * runaway growth. A workload that genuinely needs more than this should
 * say so explicitly via ADS_MODE_AUTO's own size_bytes ceiling, not rely
 * on DYNAMIC's silence to mean "unlimited." Clamped against ADS_ARENA_MAX
 * itself so this is never LARGER than the absolute platform ceiling
 * (matters on Windows, where ADS_ARENA_MAX is already only 256MB). */
#define ADS_DYNAMIC_MAX (((uint64_t)1 << 30) < ADS_ARENA_MAX ? ((uint64_t)1 << 30) : ADS_ARENA_MAX)

typedef struct { int64_t id; ADSRegion *r; } RegEntry;
static RegEntry *g_table = NULL;
static int       g_table_len = 0, g_table_cap = 0;

/* Portable lock for the process-local region table -- CRITICAL_SECTION on
 * MSVC (no pthread.h there), pthread_mutex_t everywhere else (including
 * MinGW/UCRT64, which does ship pthread.h via winpthreads). */
#if defined(_WIN32)
static CRITICAL_SECTION g_table_mtx;
static INIT_ONCE        g_table_mtx_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK _table_mtx_init(PINIT_ONCE i, PVOID p, PVOID *c) {
    (void)i; (void)p; (void)c;
    InitializeCriticalSection(&g_table_mtx);
    return TRUE;
}
static void _table_lock(void)   { InitOnceExecuteOnce(&g_table_mtx_once, _table_mtx_init, NULL, NULL); EnterCriticalSection(&g_table_mtx); }
static void _table_unlock(void) { LeaveCriticalSection(&g_table_mtx); }
#else
static pthread_mutex_t g_table_mtx = PTHREAD_MUTEX_INITIALIZER;
static void _table_lock(void)   { pthread_mutex_lock(&g_table_mtx); }
static void _table_unlock(void) { pthread_mutex_unlock(&g_table_mtx); }
#endif

uint64_t ads_now_ns(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq, ctr;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&ctr);
    return (uint64_t)((double)ctr.QuadPart * 1e9 / (double)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

/* ── Platform mapping primitives ─────────────────────────────────────────
 * Two flavors of each: CREATE (must not already exist -- fails cleanly if
 * it does, so ADS_Create can report ADS_ERR_ALREADY_EXISTS instead of
 * silently attaching to someone else's region with different params) and
 * ATTACH (must already exist -- never creates, so ADS_Attach can report
 * ADS_ERR_NOT_FOUND instead of accidentally spawning an unowned region).
 * ────────────────────────────────────────────────────────────────────── */

#if defined(_WIN32)

/* out_existed is set to 1 if the name was already taken by someone else
 * (Windows tells us this via GetLastError() == ERROR_ALREADY_EXISTS right
 * after CreateFileMappingA -- the call itself still "succeeds" and hands
 * back a handle to the EXISTING mapping in that case, which we must not
 * use/keep, since we're the create-only path here). */
static void *_map_named_create(int64_t id, const char *suffix, uint64_t size,
                                void **out_handle, int *out_existed) {
    char name[80];
    snprintf(name, sizeof(name), "Local\\ADS_%lld_%s", (long long)id, suffix);
    *out_existed = 0;
    SetLastError(0);
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                   (DWORD)(size >> 32), (DWORD)(size & 0xFFFFFFFFu), name);
    if (!h) return NULL;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        *out_existed = 1;
        return NULL;
    }
    void *view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)size);
    if (!view) { CloseHandle(h); return NULL; }
    *out_handle = h;
    return view;
}

/* Attach-only: OpenFileMappingA never creates -- fails outright if the
 * named mapping doesn't already exist. */
static void *_map_named_attach(int64_t id, const char *suffix, uint64_t size, void **out_handle) {
    char name[80];
    snprintf(name, sizeof(name), "Local\\ADS_%lld_%s", (long long)id, suffix);
    HANDLE h = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!h) return NULL;
    void *view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)size);
    if (!view) { CloseHandle(h); return NULL; }
    *out_handle = h;
    return view;
}

static int _grow_arena(ADSRegion *r, uint64_t new_size) {
    /* Windows: re-map the same named section at a larger requested size.
     * CreateFileMapping on an existing name ignores the size arg unless
     * it's the FIRST creator, so instead we track our own "reserved"
     * ceiling: allocate ADS_ARENA_MAX up front (cheap: pages aren't
     * committed until touched) and just track arena_committed logically.
     * This keeps growth O(1) with zero remapping. */
    (void)r; (void)new_size;
    return 0; /* no-op: see comment — capacity is the ADS_ARENA_MAX reserve */
}

/* Windows named kernel objects are refcounted by the OS itself: they stop
 * existing the instant the last handle across every process closes. So
 * unlike POSIX, there's no separate "unlink" step needed here -- closing
 * our handle in ads_region_destroy is already sufficient for the id to
 * become fully free (and ADS_Create-able again) once everyone's done. */
static void _unlink_named(int64_t id, const char *suffix) { (void)id; (void)suffix; }

#else /* POSIX */

static void *_map_named_create(int64_t id, const char *suffix, uint64_t size,
                                int *out_fd, int *out_existed) {
    char name[80];
    snprintf(name, sizeof(name), "/ads_%lld_%s", (long long)id, suffix);
    *out_existed = 0;
    /* 0600, not 0666: this shm object should only be openable by whoever
     * created it (the same OS user running every participant
     * process on this machine) -- not by every other local user. There
     * is no participant-identity check anywhere else in ADS (`to`/`from`
     * are just numeric bytes a caller writes, never verified against who
     * they actually are), so this file permission bit is the ONLY access
     * gate ADS has at all. At 0666 it was "any local user can open this,
     * read every message, and write into it claiming to be any
     * participant" -- 0600 narrows that to "processes running as the
     * user who created the region", which is the actual security
     * boundary this project can offer given that design. Two caveats
     * worth knowing, not fixed by this change: root/CAP_DAC_OVERRIDE
     * bypasses any Unix file permission regardless of mode bits, and a
     * legitimate multi-user setup (a service account attaching to a
     * region a different user created) would need explicit sharing
     * (e.g. running both under the same user, or a group + 0660) rather
     * than working automatically the way 0666 did. */
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        if (errno == EEXIST) *out_existed = 1;
        return NULL;
    }
    /* Explicit fchmod, not just trusting the mode argument: shm_open's
     * mode is masked by the creating process's umask exactly like
     * open()'s is, so an unusually permissive umask (rare, but not
     * impossible) could in principle widen this back out. Belt and
     * suspenders -- this is the actual security-relevant setting in this
     * function, worth not leaving to umask's mercy. */
    if (fchmod(fd, 0600) != 0) { close(fd); shm_unlink(name); return NULL; }
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); shm_unlink(name); return NULL; }
    void *view = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) { close(fd); shm_unlink(name); return NULL; }
    *out_fd = fd;
    return view;
}

/* Attach-only: no O_CREAT at all -- fails outright if the shm object
 * doesn't already exist. The creator already ftruncate'd it to the full
 * `size` (ADS_ARENA_MAX for the arena, sparse so this costs nothing), so
 * we don't need to (and shouldn't -- we're not the owner) truncate again. */
static void *_map_named_attach(int64_t id, const char *suffix, uint64_t size, int *out_fd) {
    char name[80];
    snprintf(name, sizeof(name), "/ads_%lld_%s", (long long)id, suffix);
    /* The mode argument here is irrelevant (O_CREAT isn't set, so it's
     * ignored) -- whether this attach succeeds is entirely governed by
     * the 0600 the creator set above, checked against the ATTACHING
     * process's own UID here in shm_open's normal permission check. A
     * different-UID process gets EACCES and fails to attach, same as it
     * would opening any other 0600 file it doesn't own. */
    int fd = shm_open(name, O_RDWR, 0600);
    if (fd < 0) return NULL;
    void *view = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) { close(fd); return NULL; }
    *out_fd = fd;
    return view;
}

static int _grow_arena(ADSRegion *r, uint64_t new_size) {
    /* POSIX: ftruncate the backing shm object larger, then re-mmap. We
     * reserved ADS_ARENA_MAX of *virtual* address space up front (sparse —
     * costs no physical memory until pages are touched), so growth never
     * has to move the base pointer: we just ftruncate further into the
     * already-reserved mapping. */
    if (new_size > r->arena_mapped) {
        if (ftruncate(r->arena_fd, (off_t)new_size) != 0) return -1;
        r->arena_mapped = new_size;
    }
    return 0;
}

/* POSIX shm objects, unlike Windows named mappings, do NOT auto-delete
 * when the last handle closes -- they persist under /dev/shm until
 * something explicitly shm_unlink's them (or the machine reboots). This
 * is what ads_region_destroy calls once refcount hits 0, so a fully
 * released id is actually free for a new ADS_Create instead of leaking
 * forever and silently going stale. */
static void _unlink_named(int64_t id, const char *suffix) {
    char name[80];
    snprintf(name, sizeof(name), "/ads_%lld_%s", (long long)id, suffix);
    shm_unlink(name);
}

#endif

void *ads_region_arena_ptr(ADSRegion *r) { return r->arena; }

/* Lazily create-or-attach this process's mapping of the region's event
 * ring. Called from two places: ADS_ObserverAttach (explicitly asking
 * for observation) and _record_event in ads_dispatcher.c (a DIFFERENT
 * process already turned observation on, and THIS process -- which may
 * have attached to the region long before that happened -- now needs to
 * record into a ring it's never mapped before). Both call this while
 * already holding the region-wide spinlock (ads_lock/ads_unlock in
 * ads_dispatcher.c), which is what makes the create-vs-attach decision
 * below race-free across processes: only one caller region-wide can be
 * inside this function at any moment, the same guarantee every other
 * shared mutation in this codebase already relies on. Holding a
 * spinlock across the shm_open/mmap syscalls this does is not something
 * to repeat carelessly, but it's the same tradeoff ads_region_arena_ensure
 * (just below) already makes for arena growth -- a one-time-per-region
 * cost, not a per-message one. */
int ads_region_ensure_events(ADSRegion *r, uint64_t capacity_hint) {
    if (r->events) return ADS_OK; /* already mapped in this process */

    uint64_t cap = r->hdr->event_ring_capacity;
    uint64_t bytes;

    if (cap == 0) {
        /* Nobody has created the ring yet -- this call does it. */
        cap = capacity_hint ? capacity_hint : ADS_EVENT_RING_DEFAULT_CAPACITY;
        bytes = cap * (uint64_t)sizeof(ADSEvent);
        int existed = 0;
#if defined(_WIN32)
        r->events = _map_named_create(r->id, "events", bytes, &r->events_handle, &existed);
#else
        r->events = _map_named_create(r->id, "events", bytes, &r->events_fd, &existed);
#endif
        if (!r->events && existed) {
            /* Lost a race with another process for this exact create --
             * can't happen while properly serialized under ads_lock, but
             * cheap to handle defensively rather than assume. Fall
             * through to attach instead. */
#if defined(_WIN32)
            r->events = _map_named_attach(r->id, "events", bytes, &r->events_handle);
#else
            r->events = _map_named_attach(r->id, "events", bytes, &r->events_fd);
#endif
        }
        if (!r->events) return ADS_ERR_MAP;
        r->events_mapped = bytes;
        /* Publish capacity AFTER the segment demonstrably exists -- any
         * other process observing event_ring_capacity != 0 must be able
         * to successfully attach to "events" immediately. */
        r->hdr->event_ring_capacity = cap;
    } else {
        /* Another process already created it -- just attach. */
        bytes = cap * (uint64_t)sizeof(ADSEvent);
#if defined(_WIN32)
        r->events = _map_named_attach(r->id, "events", bytes, &r->events_handle);
#else
        r->events = _map_named_attach(r->id, "events", bytes, &r->events_fd);
#endif
        if (!r->events) return ADS_ERR_MAP;
        r->events_mapped = bytes;
    }
    return ADS_OK;
}

int ads_region_arena_ensure(ADSRegion *r, uint64_t min_size) {
    ADSRegionHeader *h = r->hdr;
    if (min_size <= h->arena_committed) return 0;

    /* The hard ceiling here must never exceed whatever was actually
     * reserved as virtual address space for this arena in
     * ads_region_create/attach -- growing the backing file past that
     * (via ftruncate in _grow_arena) would succeed at the OS level but
     * leave the extra space entirely outside this process's actual
     * mapped virtual range; any write there segfaults. That reservation
     * is now mode-aware (see ads_region_create/attach) rather than
     * always the absolute platform maximum:
     *   - STATIC/AUTO (h->arena_cap != 0): the caller gave an explicit
     *     ceiling at ADS_Create time, and that's exactly what got
     *     reserved (floored/capped at sane bounds) -- so the ceiling
     *     here is that same arena_cap, capped against the absolute
     *     platform limit (ADS_ARENA_MAX) as a final safety net.
     *   - DYNAMIC (h->arena_cap == 0, meaning "no user-requested cap",
     *     NOT "no cap at all"): reserved (and therefore ceilinged) at
     *     ADS_DYNAMIC_MAX -- a much smaller, deliberate default (see
     *     that constant's own doc comment) rather than the full
     *     platform maximum, so a heavier-than-expected overflow-value
     *     workload can't silently commit real memory all the way up to
     *     ADS_ARENA_MAX just because nobody asked for a specific cap. */
    uint64_t hard_cap = (h->arena_cap != 0) ? h->arena_cap : ADS_DYNAMIC_MAX;
    if (hard_cap > ADS_ARENA_MAX) hard_cap = ADS_ARENA_MAX;
    if (min_size > hard_cap) return -1; /* can never fit regardless of growth strategy */

    uint64_t target = h->arena_committed ? h->arena_committed : ADS_ARENA_DEFAULT;
    while (target < min_size) {
        uint64_t doubled = target * 2;
        /* Overflow guard: doubled <= target only if target*2 wrapped
         * uint64_t. Not reachable in practice once hard_cap (at most
         * ADS_ARENA_MAX, itself a small, fixed constant) bounds how many
         * doublings this loop can ever need -- checked explicitly anyway
         * rather than relying on that being true forever. */
        target = (doubled > target) ? doubled : hard_cap;
        if (target >= hard_cap) { target = hard_cap; break; }
    }
    if (target > hard_cap) target = hard_cap;

    if (_grow_arena(r, target) != 0) return -1;
    h->arena_committed = target;
    return 0;
}

/* ── Open-region table (process-local) ───────────────────────────────── */

static ADSRegion *_table_find(int64_t id) {
    for (int i = 0; i < g_table_len; i++)
        if (g_table[i].id == id) return g_table[i].r;
    return NULL;
}

static int _table_insert(int64_t id, ADSRegion *r) {
    if (g_table_len >= g_table_cap) {
        int new_cap = g_table_cap ? g_table_cap * 2 : 16;
        RegEntry *grown = (RegEntry *)realloc(g_table, sizeof(RegEntry) * new_cap);
        if (!grown) return -1; /* OOM: leave the existing table intact */
        g_table = grown;
        g_table_cap = new_cap;
    }
    g_table[g_table_len].id = id;
    g_table[g_table_len].r  = r;
    g_table_len++;
    return 0;
}


/* ── Layout fingerprint ────────────────────────────────────────────────────
 * Why: ADS_ABI_VERSION is a number a human must remember to bump whenever
 * the shared-memory layout changes. Forgetting is silent and catastrophic:
 * two builds attach to the same region, disagree about where fields are,
 * and corrupt each other. This hash is computed from the compiled layout
 * itself, stamped into the region at create and compared at attach, so a
 * forgotten bump becomes ADS_ERR_VERSION_MISMATCH instead of corruption.
 * (tests/abi_layout_test.c additionally forces the bump: it pins the
 * expected version+fingerprint pair, so a layout change fails CI until a
 * person deliberately updates both.)
 *
 * Adding a member to ADSRegionHeader changes sizeof() and therefore the
 * hash even if you forget to list it below; listing it additionally
 * catches same-size reorderings. Keep the list in declaration order. */
#define ADS_LAYOUT_MEMBERS(X) \
    X(lock) \
    X(lock_pad_) \
    X(magic) \
    X(abi_version) \
    X(layout_fingerprint) \
    X(attach_lease) \
    X(mode) \
    X(arena_cap) \
    X(arena_committed) \
    X(arena_bump) \
    X(arena_free_head) \
    X(auto_dbid) \
    X(auto_drid) \
    X(last_send_ns) \
    X(free_total) \
    X(dbid_free_count) \
    X(free_bucket_head) \
    X(free_chain_next) \
    X(free_chain_prev) \
    X(dbid_generation) \
    X(addr_owner) \
    X(owner_reserved_ns) \
    X(key_bucket_head) \
    X(key_chain_next) \
    X(key_chain_prev) \
    X(to_bucket_head) \
    X(to_chain_next) \
    X(to_chain_prev) \
    X(ready_head) \
    X(ready_chain_next) \
    X(ready_chain_prev) \
    X(reserved_head) \
    X(reserved_chain_next) \
    X(reserved_chain_prev) \
    X(observer_count) \
    X(event_ring_capacity) \
    X(event_write_seq) \
    X(state) \
    X(timestamp_ns) \
    X(last_send_seq) \
    X(slots)

static uint64_t _fnv_u64(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; i++) { h ^= (v >> (8 * i)) & 0xFFu; h *= 1099511628211ull; }
    return h;
}

uint64_t ads_layout_fingerprint(void) {
    uint64_t h = 1469598103934665603ull;
    uint64_t facts[] = {
        /* the pieces of the world the layout depends on */
        sizeof(void *), sizeof(ADSRegionHeader), sizeof(ADSSlot), sizeof(ADSEvent),
        sizeof(ADSMessage), sizeof(ADSLeaseSlot),
        ADS_DIM, ADS_ADDR_COUNT, ADS_MAX_ATTACHMENTS, ADS_KEY_HASH_BUCKETS,
        ADS_EVENT_SNAPLEN, ADS_CACHE_LINE,
        /* every region-header member's offset */
#define X(m) offsetof(ADSRegionHeader, m),
        ADS_LAYOUT_MEMBERS(X)
#undef X
        /* a byte-order probe: differs between little- and big-endian hosts */
        (uint64_t)*(const uint8_t *)&(const uint32_t){0x01020304u},
    };
    for (size_t i = 0; i < sizeof facts / sizeof facts[0]; i++) h = _fnv_u64(h, facts[i]);
    return h;
}

/* Forward-declared: defined below, needed by ads_region_release above it. */
static void _teardown_partial(ADSRegion *r, int have_hdr, int have_arena);

ADSRegion *ads_region_acquire(int64_t id) {
    _table_lock();
    ADSRegion *r = _table_find(id);
    /* r->closing means ads_region_destroy() already ran concurrently and
     * removed (or is about to remove) this id -- refuse new acquisitions
     * rather than handing out a pointer whose teardown is already
     * pending. (In practice `closing` and "not in the table" collapse to
     * the same outcome here since destroy() removes the table entry
     * before setting closing, but the check costs nothing and documents
     * the invariant explicitly.) */
    if (r && !r->closing) {
        r->local_refcount++;
        _table_unlock();
        /* Renew this process's attachment lease -- every successful
         * acquire proves this process is still alive, which is exactly
         * what ads_region_sweep_dead_attachments checks for. No separate
         * heartbeat call needed: using the region IS the heartbeat. */
        /* Deliberately still under the region lock. An experiment that made
         * this a lock-free relaxed store (to save one lock round-trip per
         * API call) measured WORSE at high thread counts: 32 threads on one
         * address dropped from ~5.5M to ~2.3M ops/s with worse win-fairness
         * (2-core VM, 3 runs each). The extra lock/unlock gap seems to give
         * other waiters a window; without it the same thread re-wins. Don't
         * "optimize" this away without re-running ads_thread_bench at 32
         * threads on multi-core hardware. Accesses stay atomic regardless so
         * the lease word is never a plain/atomic mix. */
        ads_lock(r->hdr);
        LEASE_STORE(r->hdr->attach_lease[r->lease_slot].ns, ads_now_ns());
        ads_unlock(r->hdr);
        return r;
    }
    _table_unlock();
    return NULL;
}

void ads_region_release(ADSRegion *r) {
    if (!r) return;
    _table_lock();
    r->local_refcount--;
    int finish_teardown = (r->local_refcount <= 0 && r->closing);
    _table_unlock();
    if (finish_teardown) {
        /* We're the last thread out of a region whose destroy() had to
         * defer actual teardown until now. The table entry is already
         * gone (destroy() removed it before setting closing), so this is
         * safe to do without the lock held. */
        _teardown_partial(r, 1, 1);
    }
}

/* Shared teardown for a partially-constructed ADSRegion (used whenever
 * something after the header mapping fails, so we don't leak a header
 * mapping/fd/handle in those cases). */
static void _teardown_partial(ADSRegion *r, int have_hdr, int have_arena) {
#if defined(_WIN32)
    if (r->events)  { UnmapViewOfFile(r->events); CloseHandle(r->events_handle); }
    if (have_arena) { UnmapViewOfFile(r->arena); CloseHandle(r->arena_handle); }
    if (have_hdr)   { UnmapViewOfFile(r->hdr);   CloseHandle(r->hdr_handle); }
#else
    if (r->events)  { munmap(r->events, r->events_mapped); close(r->events_fd); }
    if (have_arena) { munmap(r->arena, r->arena_mapped); close(r->arena_fd); }
    if (have_hdr)   { munmap(r->hdr, ADS_HEADER_SIZE);   close(r->hdr_fd); }
#endif
    free(r);
}

int ads_region_create(int64_t id, ADSAllocMode mode, uint64_t size_bytes, ADSRegion **out) {
    _table_lock();

    /* Same process asking again for an id it already owns/holds -- that's
     * not a second creator, just the existing owner asking again. Return
     * the same handle rather than erroring. */
    ADSRegion *existing = _table_find(id);
    if (existing) { *out = existing; _table_unlock(); return ADS_OK; }

    ADSRegion *r = (ADSRegion *)calloc(1, sizeof(ADSRegion));
    r->id = id;

    int existed = 0;
#if defined(_WIN32)
    r->hdr = (ADSRegionHeader *)_map_named_create(id, "hdr", ADS_HEADER_SIZE, &r->hdr_handle, &existed);
#else
    r->hdr = (ADSRegionHeader *)_map_named_create(id, "hdr", ADS_HEADER_SIZE, &r->hdr_fd, &existed);
#endif
    if (!r->hdr) {
        free(r);
        _table_unlock();
        return existed ? ADS_ERR_ALREADY_EXISTS : ADS_ERR_MAP;
    }

    /* We're the create-only path, so nobody else could have raced us into
     * *creating* this region (the OS-level O_EXCL / handle check above is
     * the actual mutual-exclusion for that). But another process can
     * already see this shm object by name and attempt to attach the
     * instant it exists -- ads_region_attach() treats magic==
     * ADS_REGION_MAGIC as "fully initialized, safe to read." So magic
     * must NOT be set until every other field below (and the arena
     * segment itself) is actually in place; setting it here, before any
     * of that, is exactly the bug: a racing attacher could see a valid
     * magic number over an otherwise-garbage/partial header, or try to
     * attach an "arena" segment that doesn't exist yet. abi_version is
     * set here since it's static per-build and never itself examined
     * without also checking magic. magic itself is set at the very end
     * of this function, after the arena is created and sized, via a
     * release store so every write above it is guaranteed visible to any
     * other process that observes the magic value via the matching
     * acquire load in ads_region_attach(). */
    r->hdr->abi_version = ADS_ABI_VERSION;
    r->hdr->layout_fingerprint = ads_layout_fingerprint();
    r->hdr->mode        = (int32_t)mode;
    r->hdr->arena_cap   = (mode == ADS_MODE_DYNAMIC) ? 0 : size_bytes;
    r->hdr->arena_free_head = UINT64_MAX; /* ADS_FREE_LIST_END */
    LEASE_STORE(r->hdr->attach_lease[0].ns, ads_now_ns()); /* the creator claims slot 0 */
    r->lease_slot       = 0;
    r->hdr->free_total  = ADS_ADDR_COUNT;
    for (int i = 0; i < ADS_DIM; i++) r->hdr->dbid_free_count[i] = ADS_DIM;
    ads_dispatch_free_list_init(r->hdr); /* every address starts free --
        builds free_bucket_head/free_chain_next/free_chain_prev to match */
    for (int i = 0; i < ADS_ADDR_COUNT; i++) r->hdr->addr_owner[i] = -1;
    for (int i = 0; i < ADS_KEY_HASH_BUCKETS; i++) r->hdr->key_bucket_head[i] = -1;
    for (int i = 0; i < 256; i++) r->hdr->to_bucket_head[i] = -1;
    r->hdr->ready_head = -1;
    r->hdr->reserved_head = -1;
    for (int i = 0; i < ADS_ADDR_COUNT; i++) {
        r->hdr->key_chain_next[i] = -1; r->hdr->key_chain_prev[i] = -1;
        r->hdr->to_chain_next[i]  = -1; r->hdr->to_chain_prev[i]  = -1;
        r->hdr->ready_chain_next[i] = -1; r->hdr->ready_chain_prev[i] = -1;
        r->hdr->reserved_chain_next[i] = -1; r->hdr->reserved_chain_prev[i] = -1;
    }
    /* state[]/timestamp_ns[]/slots[] are already all-zero, i.e. every
     * address starts FREE — nothing more to do for those. */
    for (int i = 0; i < ADS_ADDR_COUNT; i++) {
        r->hdr->last_send_seq[i] = ADS_EVENT_SEND_SEQ_UNKNOWN;
    }

    /* Reserve the arena's virtual address space up front (sparse — no
     * physical cost until touched) so growth never relocates the base
     * pointer for any attached process. Sized to what THIS region can
     * actually ever grow into, not a blanket ADS_ARENA_MAX for every
     * region regardless of mode:
     *   - STATIC/AUTO: reserve exactly the caller's own ceiling
     *     (size_bytes) -- there's no reason to reserve more than a
     *     region that will never grow past its own explicit cap could
     *     ever use.
     *   - DYNAMIC (size_bytes==0, no cap given): reserve ADS_DYNAMIC_MAX,
     *     that mode's own deliberate default ceiling -- not the full
     *     platform maximum (see that constant's doc comment).
     * Floored at ADS_ARENA_DEFAULT (a zero-byte mmap is invalid on
     * POSIX, and there's no reason to ever reserve less than the
     * smallest amount anything here ever bump-allocates) and capped at
     * ADS_ARENA_MAX (the absolute platform ceiling) regardless of what
     * a caller asks for. */
    uint64_t reserve = (mode == ADS_MODE_DYNAMIC) ? ADS_DYNAMIC_MAX : size_bytes;
    if (reserve < ADS_ARENA_DEFAULT) reserve = ADS_ARENA_DEFAULT;
    if (reserve > ADS_ARENA_MAX) reserve = ADS_ARENA_MAX;
    int arena_existed = 0;
#if defined(_WIN32)
    r->arena = _map_named_create(id, "arena", reserve, &r->arena_handle, &arena_existed);
#else
    r->arena = _map_named_create(id, "arena", reserve, &r->arena_fd, &arena_existed);
#endif
    if (!r->arena) {
        /* Extremely unlikely (hdr and arena names are created together,
         * always by this same call) but handle it rather than assume. */
        _unlink_named(id, "hdr");
        _teardown_partial(r, 1, 0);
        _table_unlock();
        return ADS_ERR_MAP;
    }
    r->arena_mapped = reserve;

    if (size_bytes > 0) {
        if (mode == ADS_MODE_STATIC) {
            /* STATIC promises the whole arena "allocated once" up front
             * (per ads.h) -- commit all of size_bytes now. */
            ads_region_arena_ensure(r, size_bytes);
        } else if (mode == ADS_MODE_AUTO) {
            /* AUTO starts small and grows on demand up to size_bytes (its
             * ceiling) -- committing just a small first chunk here is
             * correct and matches the documented behavior. */
            ads_region_arena_ensure(r, size_bytes < ADS_ARENA_DEFAULT ? size_bytes : ADS_ARENA_DEFAULT);
        }
    }

    /* Everything above is fully in place (header fields, chain sentinels,
     * arena segment created and sized/committed per mode) -- only now is
     * it safe for another process to treat this region as valid. A
     * release store here pairs with the acquire load in
     * ads_region_attach()'s magic check, so no attaching process can
     * observe magic == ADS_REGION_MAGIC without also observing every
     * header write that happened above it in this function. */
    __atomic_store_n(&r->hdr->magic, ADS_REGION_MAGIC, __ATOMIC_RELEASE);

    if (_table_insert(id, r) != 0) {
        _unlink_named(id, "hdr");
        _unlink_named(id, "arena");
        _teardown_partial(r, 1, 1);
        _table_unlock();
        return ADS_ERR_MAP;
    }
    _table_unlock();
    *out = r;
    return ADS_OK;
}

int ads_region_attach(int64_t id, ADSRegion **out) {
    _table_lock();

    ADSRegion *existing = _table_find(id);
    if (existing) { *out = existing; _table_unlock(); return ADS_OK; }

    ADSRegion *r = (ADSRegion *)calloc(1, sizeof(ADSRegion));
    r->id = id;

#if defined(_WIN32)
    r->hdr = (ADSRegionHeader *)_map_named_attach(id, "hdr", ADS_HEADER_SIZE, &r->hdr_handle);
#else
    r->hdr = (ADSRegionHeader *)_map_named_attach(id, "hdr", ADS_HEADER_SIZE, &r->hdr_fd);
#endif
    if (!r->hdr) { free(r); _table_unlock(); return ADS_ERR_NOT_FOUND; }

#if !defined(_WIN32)
    /* The creator does shm_open(O_CREAT|O_EXCL) and ONLY THEN ftruncate()s the
     * object to full size. An attacher landing between those two steps maps a
     * zero-length object successfully (mmap doesn't check) and takes SIGBUS on
     * the first byte it reads. Report "not there yet" instead; callers poll. */
    {
        struct stat st;
        if (fstat(r->hdr_fd, &st) != 0 || (uint64_t)st.st_size < (uint64_t)ADS_HEADER_SIZE) {
            munmap(r->hdr, ADS_HEADER_SIZE); close(r->hdr_fd); free(r);
            _table_unlock();
            return ADS_ERR_NOT_FOUND;
        }
    }
#endif

    /* Validate BEFORE touching anything else in the header -- including
     * the lock itself (ads_lock reads r->hdr->lock, which means nothing
     * if this isn't actually a compatible region). A same-named shm
     * object existing is not the same thing as it being a valid,
     * ABI-compatible ADS region: previously nothing checked this at all,
     * so attaching to incompatible or garbage data would silently
     * proceed as if it were fine. See ADS_ERR_VERSION_MISMATCH's doc in
     * ads.h for what this is actually protecting against.
     *
     * The magic read is an acquire load, pairing with the release store
     * ads_region_create() does only after the entire header and arena are
     * initialized. Without this pairing, seeing magic == ADS_REGION_MAGIC
     * wouldn't actually guarantee this process observes the rest of the
     * creator's header writes (the creator's other writes could still be
     * reordered after its plain store to magic, or simply not yet visible
     * to this CPU) -- i.e. the create-side reordering fix is only
     * complete with a matching ordered read here, not a plain field
     * access. */
    uint32_t seen_magic = __atomic_load_n(&r->hdr->magic, __ATOMIC_ACQUIRE);
    if (seen_magic != ADS_REGION_MAGIC ||
        r->hdr->abi_version != ADS_ABI_VERSION ||
        r->hdr->layout_fingerprint != ads_layout_fingerprint()) {
        /* Two very different reasons to be here, and callers must be able to
         * tell them apart: (a) the creator hasn't finished initializing yet
         * (magic is the LAST thing it writes) -- transient, retry; (b) a real
         * foreign or incompatible region -- permanent, never retry.
         * "Still initializing" is only claimed when the magic is unset AND the
         * other stamped fields are either unset or ours AND the word where
         * pre-ABI-3 builds kept their magic (offset 4, which is padding in
         * this layout and so always zero here) is also zero. An older region
         * that merely has zeros where we look for the magic therefore still
         * gets the loud ADS_ERR_VERSION_MISMATCH, not an endless "retry". */
        int initializing = seen_magic == 0 &&
            *(volatile uint32_t *)((volatile uint8_t *)r->hdr + 4) == 0 &&
            (r->hdr->abi_version == 0 || r->hdr->abi_version == ADS_ABI_VERSION) &&
            (r->hdr->layout_fingerprint == 0 || r->hdr->layout_fingerprint == ads_layout_fingerprint());
#if defined(_WIN32)
        UnmapViewOfFile(r->hdr); CloseHandle(r->hdr_handle);
#else
        munmap(r->hdr, ADS_HEADER_SIZE); close(r->hdr_fd);
#endif
        free(r);
        _table_unlock();
        return initializing ? ADS_ERR_NOT_FOUND : ADS_ERR_VERSION_MISMATCH;
    }

    /* Same mode-aware sizing as ads_region_create -- see that function's
     * comment for the full reasoning. Read from the header rather than
     * a parameter (ads_region_attach only takes an id) since mode/
     * arena_cap were fixed at creation time and are already validated
     * and available here. */
    uint64_t reserve = (r->hdr->mode == ADS_MODE_DYNAMIC) ? ADS_DYNAMIC_MAX : r->hdr->arena_cap;
    if (reserve < ADS_ARENA_DEFAULT) reserve = ADS_ARENA_DEFAULT;
    if (reserve > ADS_ARENA_MAX) reserve = ADS_ARENA_MAX;
#if defined(_WIN32)
    r->arena = _map_named_attach(id, "arena", reserve, &r->arena_handle);
#else
    r->arena = _map_named_attach(id, "arena", reserve, &r->arena_fd);
#endif
    if (!r->arena) { _teardown_partial(r, 1, 0); _table_unlock(); return ADS_ERR_MAP; }
    r->arena_mapped = reserve;

    /* Claim the first free (== 0) lease slot. A slot going stale from a
     * crashed process gets reaped by ADS_SweepDeadAttachments, not by us
     * guessing at staleness here -- see attach_lease_ns's comment. */
    int slot = -1;
    ads_lock(r->hdr);
    for (int i = 0; i < ADS_MAX_ATTACHMENTS; i++) {
        if (LEASE_LOAD(r->hdr->attach_lease[i].ns) == 0) { slot = i; break; }
    }
    if (slot >= 0) LEASE_STORE(r->hdr->attach_lease[slot].ns, ads_now_ns());
    ads_unlock(r->hdr);

    if (slot < 0) {
        _teardown_partial(r, 1, 1);
        _table_unlock();
        return ADS_ERR_TOO_MANY_ATTACHMENTS;
    }
    r->lease_slot = slot;

    if (_table_insert(id, r) != 0) {
        ads_lock(r->hdr);
        LEASE_STORE(r->hdr->attach_lease[slot].ns, 0);
        ads_unlock(r->hdr);
        _teardown_partial(r, 1, 1);
        _table_unlock();
        return ADS_ERR_MAP;
    }
    _table_unlock();
    *out = r;
    return ADS_OK;
}

int ads_region_destroy(int64_t id) {
    _table_lock();
    for (int i = 0; i < g_table_len; i++) {
        if (g_table[i].id == id) {
            ADSRegion *r = g_table[i].r;

            /* Remove from the table FIRST, before anything else -- this
             * is what makes ads_region_acquire() start refusing new
             * callers immediately, even before we've decided whether we
             * can tear down right now or have to defer it. */
            g_table[i] = g_table[g_table_len - 1];
            g_table_len--;

            ads_lock(r->hdr);
            LEASE_STORE(r->hdr->attach_lease[r->lease_slot].ns, 0); /* give back our slot */
            int last_out = 1;
            for (int j = 0; j < ADS_MAX_ATTACHMENTS; j++) {
                if (LEASE_LOAD(r->hdr->attach_lease[j].ns) != 0) { last_out = 0; break; }
            }
            ads_unlock(r->hdr);

            if (last_out) {
                /* No-op on Windows (OS already frees the named mapping once
                 * every handle closes below); on POSIX this is the step
                 * that actually makes the id available for a new
                 * ADS_Create again instead of leaking under /dev/shm
                 * forever. */
                _unlink_named(id, "hdr");
                _unlink_named(id, "arena");
                if (r->hdr->event_ring_capacity != 0) _unlink_named(id, "events");
            }

            /* If another thread in this process is still mid-operation
             * inside this region (local_refcount > 0 -- see
             * ads_region_acquire/release), we must NOT unmap/free out
             * from under it. Mark it closing and let whichever
             * ads_region_release() brings the count to 0 do the actual
             * teardown instead. Otherwise, nobody's using it locally
             * right now, so it's safe to tear down immediately. */
            if (r->local_refcount > 0) {
                r->closing = 1;
            } else {
                _table_unlock();
                _teardown_partial(r, 1, 1);
                return ADS_OK;
            }

            _table_unlock();
            return ADS_OK;
        }
    }
    _table_unlock();
    return ADS_ERR_NOT_FOUND;
}

int ads_region_sweep_dead_attachments(ADSRegion *r, uint64_t timeout_ns) {
    /* Mirrors ads_dispatch_sweep_reservations exactly, one level up: same
     * lease-expiry idea, applied to whole-region attachments instead of
     * RTP ranges. Reclaims any slot nobody's renewed within timeout_ns --
     * e.g. a process that crashed without calling ADS_Destroy -- so a
     * dead process's hold on this id doesn't last forever. */
    ADSRegionHeader *h = r->hdr;
    int reaped = 0;
    uint64_t now = ads_now_ns();
    ads_lock(h);
    for (int i = 0; i < ADS_MAX_ATTACHMENTS; i++) {
        if (i == r->lease_slot) continue; /* never reap our own slot -- we're
            actively running this function right now, which is itself proof
            of life; don't trust a timestamp reading over that. */
        if (LEASE_LOAD(h->attach_lease[i].ns) != 0 && (now - LEASE_LOAD(h->attach_lease[i].ns)) > timeout_ns) {
            LEASE_STORE(h->attach_lease[i].ns, 0);
            reaped++;
        }
    }
    ads_unlock(h);
    return reaped;
}

int ads_region_attachment_count(ADSRegion *r) {
    ADSRegionHeader *h = r->hdr;
    int count = 0;
    ads_lock(h);
    for (int i = 0; i < ADS_MAX_ATTACHMENTS; i++) {
        if (LEASE_LOAD(h->attach_lease[i].ns) != 0) count++;
    }
    ads_unlock(h);
    return count;
}
