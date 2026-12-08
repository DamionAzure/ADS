/* attach_race_test.c -- ADS_Attach racing ADS_Create (POSIX).
 *
 * ADS_Create makes the shared-memory object visible, THEN sizes it, THEN
 * initializes it, and writes the magic number last. An ADS_Attach landing
 * anywhere in that window used to either SIGBUS (object not yet sized) or
 * return ADS_ERR_VERSION_MISMATCH (magic not yet written) -- and a client
 * that retries on NOT_FOUND, as documented, would then give up on a region
 * that was about to be perfectly fine. Now: any half-built region reads as
 * NOT_FOUND (retry), while a genuinely foreign/old region still reads as
 * VERSION_MISMATCH (don't retry). Exits nonzero on failure. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "ads.h"
#include "../src/ads_internal.h"

static int failures;
static void check(int cond, const char *what) {
    printf("[%s] %s\n", cond ? "OK" : "FAIL", what);
    if (!cond) failures++;
}

/* Plant a hand-built /ads_<id>_hdr; returns the mapped header or NULL. */
static void *plant(int64_t id, size_t size) {
    char name[64]; snprintf(name, sizeof name, "/ads_%lld_hdr", (long long)id);
    shm_unlink(name);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return NULL;
    if (size && ftruncate(fd, (off_t)size) != 0) { close(fd); return NULL; }
    if (!size) { close(fd); return (void *)1; }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}
static void unplant(int64_t id) {
    char name[64];
    snprintf(name, sizeof name, "/ads_%lld_hdr", (long long)id);   shm_unlink(name);
    snprintf(name, sizeof name, "/ads_%lld_arena", (long long)id); shm_unlink(name);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);

    /* 1. created but not yet sized (zero-length object): used to SIGBUS */
    plant(990101, 0);
    check(ADS_Attach(990101) == ADS_ERR_NOT_FOUND, "unsized object -> NOT_FOUND (no SIGBUS)");
    unplant(990101);

    /* 2. sized but all zero: creator hasn't initialized yet */
    void *h = plant(990102, sizeof(ADSRegionHeader));
    check(h && ADS_Attach(990102) == ADS_ERR_NOT_FOUND, "sized but uninitialized -> NOT_FOUND");
    unplant(990102);

    /* 3. a region from a pre-ABI-3 build: its magic lived at offset 4 */
    h = plant(990103, sizeof(ADSRegionHeader));
    if (h) *(uint32_t *)((char *)h + 4) = ADS_REGION_MAGIC;
    check(h && ADS_Attach(990103) == ADS_ERR_VERSION_MISMATCH, "older-layout region -> VERSION_MISMATCH (not an endless 'retry')");
    unplant(990103);

    /* 4. garbage where the magic should be */
    h = plant(990104, sizeof(ADSRegionHeader));
    if (h) *(uint32_t *)((char *)h + ADS_CACHE_LINE) = 0x12345678u;
    check(h && ADS_Attach(990104) == ADS_ERR_VERSION_MISMATCH, "garbage magic -> VERSION_MISMATCH");
    unplant(990104);

    /* 5. the real race, many times: a poller must see NOT_FOUND... then OK,
     *    and must NEVER see VERSION_MISMATCH or crash. */
    int bad = 0;
    for (int i = 0; i < 40; i++) {
        int64_t id = 990200 + i;
        pid_t p = fork();
        if (p == 0) {                         /* poller: attach as early as possible */
            int rc, saw_mismatch = 0;
            for (long spins = 0; spins < 20000000L; spins++) {
                rc = ADS_Attach(id);
                if (rc == ADS_OK) _exit(saw_mismatch ? 3 : 0);
                if (rc == ADS_ERR_VERSION_MISMATCH) saw_mismatch = 1;
                /* NOT_FOUND: keep polling, exactly as ads.h documents */
            }
            _exit(4);
        }
        usleep((useconds_t)(i % 7) * 300);    /* vary the interleaving */
        int rc = ADS_Create(id, ADS_MODE_DYNAMIC, 0);
        int st = 0; waitpid(p, &st, 0);
        if (rc != ADS_OK || !WIFEXITED(st) || WEXITSTATUS(st) != 0) { bad++; printf("    iteration %d: create=%d child=%d\n", i, rc, WIFEXITED(st) ? WEXITSTATUS(st) : -1); }
        ADS_Destroy(id);
        unplant(id);
    }
    check(bad == 0, "40 create/attach races: poller always got OK, never VERSION_MISMATCH or SIGBUS");
    return failures != 0;
}
