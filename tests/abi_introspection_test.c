/* abi_introspection_test.c -- ADS_AbiVersion / ADS_EventSize /
 * ADS_EventFieldOffset must agree with the header this test was compiled
 * against. A binding that mirrors ADSEvent by hand does the same compare
 * at load time. Returns nonzero on any failure. */
#include <stdio.h>
#include <stddef.h>
#include "ads.h"

static int failures;
static void check(int cond, const char *what) {
    printf("[%s] %s\n", cond ? "OK" : "FAIL", what);
    if (!cond) failures++;
}

int main(void) {
    check(ADS_AbiVersion() == 4, "ADS_AbiVersion() == 4");
    check(ADS_EventSize() == sizeof(ADSEvent), "ADS_EventSize() == sizeof(ADSEvent)");
#define OFF(f) check(ADS_EventFieldOffset(#f) == (int)offsetof(ADSEvent, f), "offset of " #f)
    OFF(seq); OFF(ts_ns); OFF(kind); OFF(to); OFF(from); OFF(dbid); OFF(drid);
    OFF(verb); OFF(fn); OFF(type); OFF(key); OFF(value_len); OFF(captured_len);
    OFF(send_seq); OFF(value);
    check(ADS_MessageSize() == sizeof(ADSMessage), "ADS_MessageSize() == sizeof(ADSMessage)");
#define MOFF(f) check(ADS_MessageFieldOffset(#f) == (int)offsetof(ADSMessage, f), "message offset of " #f)
    MOFF(to); MOFF(from); MOFF(dbid); MOFF(drid); MOFF(verb); MOFF(fn); MOFF(type);
    MOFF(key); MOFF(value); MOFF(value_len);
    check(ADS_MessageFieldOffset("nope") == -1, "unknown message field -> -1");
    check(ADS_LayoutFingerprint() != 0, "layout fingerprint is nonzero");
    check(ADS_LayoutFingerprint() == ADS_LayoutFingerprint(), "layout fingerprint is deterministic");
    check(ADS_EventFieldOffset("no_such_field") == -1, "unknown field -> -1");
    check(ADS_EventFieldOffset(NULL) == -1, "NULL field -> -1");
    return failures != 0;
}
