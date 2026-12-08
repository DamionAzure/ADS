/* abi_layout_test.c -- pins the ABI. See abi_golden.h. Nonzero exit on any
 * mismatch, with a message saying exactly what to do about it. */
#include <stdio.h>
#include "ads.h"
#include "abi_golden.h"

int main(void) {
    int failures = 0;
    unsigned v = ADS_AbiVersion();
    unsigned long long fp = (unsigned long long)ADS_LayoutFingerprint();

    if (v == ABI_GOLDEN_VERSION && fp == ABI_GOLDEN_FINGERPRINT) {
        printf("[OK] ABI version %u, layout fingerprint 0x%016llx: matches tests/abi_golden.h\n", v, fp);
    } else if (v == ABI_GOLDEN_VERSION) {
        printf("[FAIL] the shared-memory layout CHANGED but ADS_ABI_VERSION is still %u.\n"
               "       fingerprint is now 0x%016llx (golden: 0x%016llx).\n"
               "       Bump ADS_ABI_VERSION in src/ads_internal.h, then update tests/abi_golden.h.\n",
               v, fp, (unsigned long long)ABI_GOLDEN_FINGERPRINT);
        failures++;
    } else {
        printf("[FAIL] ADS_ABI_VERSION is %u but tests/abi_golden.h still says %u.\n"
               "       Set ABI_GOLDEN_VERSION %uu and ABI_GOLDEN_FINGERPRINT 0x%016llxull.\n",
               v, ABI_GOLDEN_VERSION, v, fp);
        failures++;
    }
    if (ADS_EventSize() == ABI_GOLDEN_EVENT_SIZE) printf("[OK] sizeof(ADSEvent) == %u\n", ABI_GOLDEN_EVENT_SIZE);
    else { printf("[FAIL] sizeof(ADSEvent) is %u, golden %u\n", ADS_EventSize(), ABI_GOLDEN_EVENT_SIZE); failures++; }
    if (sizeof(void *) != 8 || ADS_MessageSize() == ABI_GOLDEN_MESSAGE_SIZE) printf("[OK] sizeof(ADSMessage) == %u (64-bit)\n", (unsigned)ADS_MessageSize());
    else { printf("[FAIL] sizeof(ADSMessage) is %u, golden %u\n", ADS_MessageSize(), ABI_GOLDEN_MESSAGE_SIZE); failures++; }
    return failures != 0;
}
