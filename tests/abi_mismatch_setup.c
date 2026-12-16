/* abi_mismatch_setup.c — first half of a two-process test (run this,
 * then run abi_mismatch_attach as a genuinely separate process
 * invocation -- NOT fork(), which would just inherit this process's
 * in-memory region table and make the second half's attach a cache hit
 * instead of a real fresh attach; see crash_sim.c/survivor.c for the
 * same two-binary pattern used here for the same reason).
 *
 * Creates a region normally, then corrupts its abi_version in place to
 * simulate "this region was created by an incompatible build" --
 * exactly the scenario ADS_ERR_VERSION_MISMATCH exists for.
 */
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif
#include "ads.h"
#include "../src/ads_internal.h"

/* argv[1]: "version" (default) corrupts abi_version; "fingerprint" leaves the
 * version number CORRECT and corrupts only layout_fingerprint -- the
 * "someone changed the layout and forgot to bump ADS_ABI_VERSION" case. */
int main(int argc, char **argv) {
    int use_fp = argc > 1 && strcmp(argv[1], "fingerprint") == 0;
    int64_t id = use_fp ? 995003 : 995002;
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) {
        printf("create failed\n");
        return 1;
    }
    ADSRegion *r = ads_region_acquire(id);
    if (!r) { printf("acquire failed\n"); return 1; }
    if (use_fp) r->hdr->layout_fingerprint ^= 0x1ull;   /* version stays correct */
    else        r->hdr->abi_version = 0xDEADBEEF;       /* simulate an incompatible build */
    ads_region_release(r);
    printf("abi_mismatch_setup: created ADS %lld and corrupted its abi_version, "
           "now exiting WITHOUT calling ADS_Destroy\n", (long long)id);
    /* argv[2] == "hold": keep this process (and so the region) alive until the runner kills it. Windows
     * needs this: a named mapping disappears when its last holder exits. */
    if (argc > 2 && strcmp(argv[2], "hold") == 0) {
        printf("READY\n"); fflush(stdout);
        for (;;) SLEEP_MS(100);
    }
    return 0; /* deliberately no ADS_Destroy -- leave the region for the next process */
}
