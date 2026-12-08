/* examples/example.c — minimal demonstration of the standalone ADS library.
 * Any language capable of loading ads.dll / libads.so can do this same
 * sequence via its own FFI layer; this is just the plain-C version. */
#include <stdio.h>
#include <string.h>
#include "ads.h"

int main(void) {
    /* ADS.Create(573, Static, 5mb) */
    int rc = ADS_Create(573, ADS_MODE_STATIC, 5 * 1024 * 1024);
    if (rc != ADS_OK) { fprintf(stderr, "create failed: %d\n", rc); return 1; }

    /* ADS.Send — explicit address 1:1, a short value, and a Key so the
     * receiver can also find it by name. */
    const char *msg = "hello from example.c";
    int32_t addr = ADS_Send(573,
                             /*to=*/1, /*from=*/0,
                             /*dbid=*/1, /*drid=*/1,
                             "notify", "greet",
                             "string", "Var1",
                             msg, (uint32_t)strlen(msg) + 1);
    if (addr < 0) { fprintf(stderr, "send failed: %d\n", addr); return 1; }
    printf("sent to address %d:%d\n", (addr >> 8) & 0xFF, addr & 0xFF);

    /* ADS.Receive(msg, 001) -- by explicit address */
    ADSMessage out;
    if (ADS_Receive(573, 1, 1, &out) == ADS_OK) {
        printf("received by address: %s (key=%s)\n", (char *)out.value, out.key);
        ADS_FreeMessage(&out);
    }

    /* Send again so we can demonstrate ADS.Receive(msg, 'Var1') */
    ADS_Send(573, 1, 0, 2, 1, "notify", "greet", "string", "Var1", msg, (uint32_t)strlen(msg) + 1);
    if (ADS_ReceiveByKey(573, "Var1", &out) == ADS_OK) {
        printf("received by key 'Var1': %s\n", (char *)out.value);
        ADS_FreeMessage(&out);
    }

    ADS_Destroy(573);
    return 0;
}
