/* abi_mismatch_attach.c — second half; run abi_mismatch_setup first, as
 * a genuinely separate process invocation (see that file's comment for
 * why fork() alone wouldn't actually test this). This process has never
 * touched ADS 995002 before, so its attempt to ADS_Attach it is a real,
 * fresh attach with nothing cached -- exactly the case
 * ADS_ERR_VERSION_MISMATCH's check needs to run on.
 */
#include <stdio.h>
#include <string.h>
#include "ads.h"

#if !defined(_WIN32)
#include <sys/mman.h>
#endif

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("[OK] %s\n", msg); \
    else { printf("[FAIL] %s\n", msg); failures++; } \
} while (0)

int main(int argc, char **argv) {
    int use_fp = argc > 1 && strcmp(argv[1], "fingerprint") == 0;
    int64_t id = use_fp ? 995003 : 995002;
    int rc = ADS_Attach(id);
    printf("ADS_Attach returned %d\n", rc);
    CHECK(rc == ADS_ERR_VERSION_MISMATCH,
          use_fp ? "same ABI number but a different layout fingerprint is still refused (ADS_ERR_VERSION_MISMATCH)"
                 : "a fresh attach to a version-corrupted region gets ADS_ERR_VERSION_MISMATCH");
    CHECK(rc != ADS_OK, "specifically confirms it did NOT silently succeed");

    /* Can't clean up via ADS_Destroy here -- it requires this process to
     * already have a valid local attachment (see ads_region_destroy),
     * which this process correctly never got, for good reason: destroy
     * itself reads region fields too, so it needs exactly the same
     * "this is a layout I can trust" guarantee a successful attach
     * establishes. A version-mismatched region is consequently
     * unattachable AND undestroyable through the public API by design
     * -- consistent, not a gap. Clean up the leftover shm objects
     * directly instead, bypassing ADS entirely, purely so this test
     * doesn't leak /dev/shm entries across repeated runs. */
#if !defined(_WIN32)
    char name[64];
    snprintf(name, sizeof(name), "/ads_%lld_hdr", (long long)id);
    shm_unlink(name);
    snprintf(name, sizeof(name), "/ads_%lld_arena", (long long)id);
    shm_unlink(name);
#endif

    printf("\n%s\n", failures == 0 ? "[OK] all ABI version-check checks passed" : "[FAIL] see failures above");
    return failures == 0 ? 0 : 1;
}
