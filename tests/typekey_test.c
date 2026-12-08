#include <stdio.h>
#include <string.h>
#include "ads.h"

int main(void) {
    ADS_Create(995, ADS_MODE_DYNAMIC, 0);

    /* 35 chars + nul = fits in the new 36-byte key; would NOT have fit in
     * the old 24-byte one. */
    const char *long_key = "playerInventorySlotChangedEventXX"; /* 34 chars */
    printf("key length: %zu (fits in 36? %s, fit in old 24? %s)\n",
           strlen(long_key), strlen(long_key) < 36 ? "yes" : "no",
           strlen(long_key) < 24 ? "yes" : "no");

    int32_t a = ADS_Send(995, 1, 0, 3, 3, "send", "f", "Float64", long_key, "3.14", 5);
    printf("send -> %d\n", a);

    ADSMessage out;
    ADS_Receive(995, 3, 3, &out);
    printf("received key: \"%s\"  (matches: %s)\n", out.key, strcmp(out.key, long_key) == 0 ? "yes" : "NO -- BUG");
    printf("received type: \"%s\"\n", out.type);
    ADS_FreeMessage(&out);

    ADS_Destroy(995);
    return 0;
}
