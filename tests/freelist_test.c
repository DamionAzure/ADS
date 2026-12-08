/* freelist_test.c -- the per-DBID free-address index (ABI 3 layout) under churn.
 * Randomly auto-assign-sends and receives, with a model of which addresses
 * are occupied, and checks: auto-assign never returns an occupied address,
 * never returns one reserved to someone else, ADS_ERR_FULL only when really
 * full, and every address is reusable after being freed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ads.h"
static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("[FAIL] %s\n", m); fails++; } else printf("[OK] %s\n", m); } while (0)
int main(void) {
    const int64_t id = 995010;
    if (ADS_Create(id, ADS_MODE_DYNAMIC, 0) != ADS_OK) { puts("[FAIL] create"); return 1; }
    static unsigned char occ[65536];
    int count = 0, dup = 0, reserved_hit = 0, bad_full = 0, lost = 0;
    /* reserve DBID 9, drids 0..99 for owner 5: auto-assign by others must skip them */
    CHECK(ADS_ReserveRange(id, 9, 0, 99, 5) == ADS_OK, "reserve 9:0-99 for owner 5");
    srand(12345);
    for (int i = 0; i < 400000; i++) {
        int op = rand() % 100;
        if (op < 55 || count == 0) {
            int32_t a = ADS_Send(id, 1, 7, 0, 0, "v", "f", "t", "k", "x", 2);
            if (a < 0) { if (count < 65536 - 100) bad_full++; continue; }
            int d = (a >> 8) & 255, r = a & 255;
            if (occ[a & 0xffff]) dup++;
            if (d == 9 && r < 100) reserved_hit++;
            occ[a & 0xffff] = 1; count++;
        } else {
            int a = rand() & 0xffff;
            for (int t = 0; t < 65536 && !occ[a]; t++) a = (a + 1) & 0xffff;
            ADSMessage m;
            if (ADS_Receive(id, a >> 8, a & 255, &m) == ADS_OK) { ADS_FreeMessage(&m); occ[a] = 0; count--; }
            else lost++;
        }
    }
    CHECK(dup == 0, "auto-assign never returned an occupied address");
    CHECK(reserved_hit == 0, "auto-assign never returned another owner's reserved address");
    CHECK(bad_full == 0, "no spurious ADS_ERR_FULL");
    CHECK(lost == 0, "every address the model says is occupied was receivable");
    /* drain, then fill completely: all 65536-100 unreserved addresses must be assignable once */
    for (int a = 0; a < 65536; a++) if (occ[a]) { ADSMessage m; if (ADS_Receive(id, a >> 8, a & 255, &m) == ADS_OK) ADS_FreeMessage(&m); occ[a] = 0; }
    int got = 0; for (;;) { int32_t a = ADS_Send(id, 1, 7, 0, 0, "v", "f", "t", "k", "x", 2); if (a < 0) break; if (occ[a & 0xffff]) dup++; occ[a & 0xffff] = 1; got++; }
    CHECK(got == 65536 - 100, "after churn+drain, exactly the 65436 unreserved addresses are assignable");
    CHECK(dup == 0, "no duplicates while refilling");
    ADS_Destroy(id);
    return fails != 0;
}
