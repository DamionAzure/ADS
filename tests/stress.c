#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "ads.h"

static void check(int cond, const char *what) {
    printf("[%s] %s\n", cond ? "OK" : "FAIL", what);
}

int main(void) {
    int64_t id = 900;
    /* small STATIC region: 8KB arena so it's easy to exhaust */
    int rc = ADS_Create(id, ADS_MODE_STATIC, 8 * 1024);
    check(rc == ADS_OK, "create STATIC 8KB");

    /* 1. overflow value (>400 bytes) round-trips correctly */
    char big[1000];
    for (int i = 0; i < 1000; i++) big[i] = (char)('A' + (i % 26));
    int32_t addr = ADS_Send(id, 1, 0, 2, 2, "v", "f", "t", "BigKey", big, sizeof(big));
    check(addr >= 0, "send overflow value");
    ADSMessage out;
    rc = ADS_Receive(id, 2, 2, &out);
    check(rc == ADS_OK && out.value_len == 1000 && memcmp(out.value, big, 1000) == 0,
          "receive overflow value byte-exact");
    ADS_FreeMessage(&out);

    /* 2. STATIC cap enforcement: try to blow past 8KB */
    int rejected = 0;
    for (int i = 0; i < 20; i++) {
        char blk[1000];
        memset(blk, 'x', sizeof(blk));
        int32_t a = ADS_Send(id, 1, 0, 3, (uint8_t)i, "v", "f", "t", "cap", blk, sizeof(blk));
        if (a == ADS_ERR_ARENA_FULL) { rejected = 1; break; }
    }
    check(rejected, "STATIC arena cap eventually rejects sends");

    /* 3. embedded NUL in an inline value: value_len should reflect the
     *    full sent length, not truncate at the embedded NUL (known
     *    limitation -- documented, expected to currently FAIL) */
    char withnul[10] = {'a','b','\0','c','d','e','f','g','h','i'};
    ADS_Send(id, 1, 0, 5, 5, "v", "f", "t", "nulkey", withnul, sizeof(withnul));
    rc = ADS_Receive(id, 5, 5, &out);
    check(rc == ADS_OK && out.value_len == sizeof(withnul), "inline value with embedded NUL preserves length");
    ADS_FreeMessage(&out);

    /* 4. explicit send to address 0:0 -- known quirk: dbid=drid=0 always
     *    means "auto-assign", so you can never explicitly target 0:0 via
     *    Send. Whether auto-assign itself ever LANDS on 0:0 depends on the
     *    batching policy: since the fresh-batch-rolls-dbid fix, a fresh
     *    region's first auto-assigned send now goes to 1:0 (dbid always
     *    advances before placing), so 0:0 is only reachable if auto_dbid
     *    wraps all the way around from 255 back to 0. */
    int32_t a00 = ADS_Send(id, 1, 0, 0, 0, "v", "f", "t", "zero", "hi", 3);
    check(a00 != -1, "explicit send to 0:0 is treated as auto-assign, not rejected");

    /* 5. ReceiveByKey across many addresses */
    for (int i = 10; i < 15; i++)
        ADS_Send(id, 1, 0, 4, (uint8_t)i, "v", "f", "t", "ScanKey", "z", 2);
    rc = ADS_ReceiveByKey(id, "ScanKey", &out);
    check(rc == ADS_OK, "receive by key finds a match");
    ADS_FreeMessage(&out);

    /* 6. auto-assign address (dbid=drid=0) */
    int32_t auto_addr = ADS_Send(id, 9, 0, 0, 0, "v", "f", "t", "auto1", "y", 2);
    check(auto_addr >= 0, "auto-assign send succeeds");
    printf("auto_addr = %d:%d\n", (auto_addr >> 8) & 0xFF, auto_addr & 0xFF);

    ADS_Destroy(id);
    printf("done\n");
    return 0;
}
