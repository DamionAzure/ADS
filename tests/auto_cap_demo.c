/* auto_cap_demo.c — proves ADS_MODE_AUTO's size_bytes is a REAL,
 * enforced ceiling well below the 16GB hard ceiling ADS_ARENA_MAX
 * imposes on everything -- i.e. that "can we cap the arena below 16GB"
 * is already yes, via AUTO mode instead of DYNAMIC.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ads.h"

int main(void) {
    int64_t id = 996001;
    uint64_t cap = 1 * 1024 * 1024; /* 1MB ceiling -- deliberately tiny */
    if (ADS_Create(id, ADS_MODE_AUTO, cap) != ADS_OK) { printf("create failed\n"); return 1; }

    /* A value comfortably within the 1MB cap should work fine. */
    int ok_len = 500 * 1024; /* 500KB */
    char *okbuf = (char *)malloc(ok_len);
    memset(okbuf, 'A', ok_len);
    int rc1 = ADS_Send(id, 1, 1, 0, 0, "info", "f", "Text", "withinCap", okbuf, ok_len);
    free(okbuf);
    printf("[%s] 500KB value (well within the 1MB AUTO cap): rc=%d\n", rc1 >= 0 ? "OK" : "FAIL", rc1);

    /* A value that would blow past the 1MB cap should be cleanly
     * rejected -- not silently allowed, not a crash. */
    int big_len = 5 * 1024 * 1024; /* 5MB -- 5x the cap */
    char *bigbuf = (char *)malloc(big_len);
    memset(bigbuf, 'B', big_len);
    int rc2 = ADS_Send(id, 1, 1, 5, 5, "info", "f", "Text", "overCap", bigbuf, big_len);
    free(bigbuf);
    printf("[%s] 5MB value (5x the 1MB AUTO cap): rc=%d (expect ADS_ERR_ARENA_FULL=%d)\n",
           rc2 == ADS_ERR_ARENA_FULL ? "OK" : "FAIL", rc2, ADS_ERR_ARENA_FULL);

    ADS_Destroy(id);
    return 0;
}
