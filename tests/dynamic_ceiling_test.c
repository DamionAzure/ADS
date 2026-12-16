/* dynamic_ceiling_test.c — proves two things from the same session's
 * work: (1) ADS_MODE_DYNAMIC now has its own real ceiling (ADS_DYNAMIC_MAX,
 * 1GB) rather than growing all the way to the absolute platform maximum
 * (16GB POSIX) just because nobody specified a cap, and (2) the virtual
 * reservation itself is now sized to what each region can actually grow
 * into (checked via the real on-disk size of the backing shm object),
 * not a blanket reservation for every region regardless of mode.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif
#include "ads.h"

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("[OK] %s\n", msg); \
    else { printf("[FAIL] %s\n", msg); failures++; } \
} while (0)

/* Size of the arena's reservation. POSIX: the backing shm object's size. Windows: the size of a
 * fresh view of the named mapping (the mapping is created at exactly the reserved size, rounded to a page). */
static long long shm_size(int64_t id, const char *suffix) {
#ifdef _WIN32
    char name[128];
    snprintf(name, sizeof(name), "Local\\ADS_%lld_%s", (long long)id, suffix);
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, name);
    if (!h) return -1;
    long long sz = -1;
    void *v = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);          /* 0 = the whole mapping */
    if (v) {
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery(v, &mi, sizeof mi)) sz = (long long)mi.RegionSize;
        UnmapViewOfFile(v);
    }
    CloseHandle(h);
    return sz;
#else
    char path[128];
    snprintf(path, sizeof(path), "/dev/shm/ads_%lld_%s", (long long)id, suffix);
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (long long)st.st_size;
#endif
}

int main(void) {
    /* ── Part 1: DYNAMIC's virtual reservation is now ~1GB, not 16GB. ── */
    int64_t id_dyn = 997001;
    CHECK(ADS_Create(id_dyn, ADS_MODE_DYNAMIC, 0) == ADS_OK, "create a DYNAMIC region");
    long long dyn_reserve = shm_size(id_dyn, "arena");
    printf("DYNAMIC arena reservation: %lld bytes (%.2f MB)\n", dyn_reserve, dyn_reserve / (1024.0*1024.0));
    CHECK(dyn_reserve > 0 && dyn_reserve <= (1024LL*1024*1024 + 1), "DYNAMIC's reservation is at most ~1GB, not 16GB");
    CHECK(dyn_reserve < 2LL*1024*1024*1024, "DYNAMIC's reservation is nowhere near the old 16GB default");

    /* A value comfortably within the new 1GB ceiling should still work. */
    int ok_len = 10 * 1024 * 1024; /* 10MB */
    char *okbuf = (char *)malloc(ok_len);
    memset(okbuf, 'A', ok_len);
    int rc1 = ADS_Send(id_dyn, 1, 1, 0, 0, "info", "f", "Text", "withinDynCeiling", okbuf, ok_len);
    free(okbuf);
    CHECK(rc1 >= 0, "a 10MB value sends fine under DYNAMIC's new 1GB ceiling");

    ADS_Destroy(id_dyn);

    /* ── Part 2: AUTO/STATIC reserve exactly their own ceiling, not 16GB. ── */
    int64_t id_auto = 997002;
    uint64_t auto_cap = 2 * 1024 * 1024; /* 2MB ceiling */
    CHECK(ADS_Create(id_auto, ADS_MODE_AUTO, auto_cap) == ADS_OK, "create an AUTO region with a 2MB ceiling");
    long long auto_reserve = shm_size(id_auto, "arena");
    printf("AUTO (2MB cap) arena reservation: %lld bytes\n", auto_reserve);
    CHECK((uint64_t)auto_reserve == auto_cap, "AUTO's reservation exactly matches its own requested ceiling, not 16GB or 1GB");
    ADS_Destroy(id_auto);

    int64_t id_static = 997003;
    uint64_t static_size = 500 * 1024; /* 500KB */
    CHECK(ADS_Create(id_static, ADS_MODE_STATIC, static_size) == ADS_OK, "create a STATIC region with a 500KB size");
    long long static_reserve = shm_size(id_static, "arena");
    printf("STATIC (500KB) arena reservation: %lld bytes\n", static_reserve);
    CHECK((uint64_t)static_reserve == static_size, "STATIC's reservation exactly matches its own size_bytes");
    ADS_Destroy(id_static);

    /* ── Part 3: a tiny/zero request still gets a sane floor, not a
     * zero-byte (invalid) mmap. ── */
    int64_t id_tiny = 997004;
    CHECK(ADS_Create(id_tiny, ADS_MODE_STATIC, 0) == ADS_OK, "create a STATIC region with size_bytes=0 doesn't crash");
    long long tiny_reserve = shm_size(id_tiny, "arena");
    CHECK(tiny_reserve > 0, "a zero-size STATIC region still gets a nonzero (floored) reservation, not a failed mmap");
    ADS_Destroy(id_tiny);

    printf("\n%s\n", failures == 0 ? "[OK] all dynamic-ceiling/reservation-sizing checks passed" : "[FAIL] see failures above");
    return failures == 0 ? 0 : 1;
}
