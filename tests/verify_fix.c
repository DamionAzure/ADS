/* verify_fix.c — proves both ADS_Observer fixes work:
 *  1. ADS_ObserverGetCapacity exists and reports correctly, including
 *     detecting a capacity_hint mismatch on a second attacher.
 *  2. ADSEvent.send_seq correctly correlates a SEND with its CONSUMED
 *     event, even when the SAME address is reused rapidly AND the
 *     observer's ring is deliberately too small to hold every event
 *     (forcing drops) -- the exact pathological case that broke naive
 *     by-address pairing in the field.
 */
#include "ads.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>

#define ADS_ID 777001

int main(void) {
    remove("/dev/shm/ads_777001_hdr");
    remove("/dev/shm/ads_777001_arena");
    remove("/dev/shm/ads_777001_events");

    assert(ADS_Create(ADS_ID, ADS_MODE_DYNAMIC, 0) == ADS_OK);
    printf("created ADS %d\n", ADS_ID);

    /* ── Test 1: ADS_ObserverGetCapacity ─────────────────────────── */
    uint64_t cap_before;
    int rc = ADS_ObserverGetCapacity(ADS_ID, &cap_before);
    assert(rc == ADS_ERR_NOT_FOUND); /* no observer attached yet */
    printf("[PASS] ADS_ObserverGetCapacity before any attach -> ADS_ERR_NOT_FOUND\n");

    /* First attach: small ring (16 events), deliberately tiny to force
     * drops in test 2 below. */
    assert(ADS_ObserverAttach(ADS_ID, 16) == ADS_OK);
    uint64_t cap;
    rc = ADS_ObserverGetCapacity(ADS_ID, &cap);
    assert(rc == ADS_OK);
    assert(cap == 16);
    printf("[PASS] ADS_ObserverGetCapacity after attach(hint=16) -> %llu\n", (unsigned long long)cap);

    /* Second "attacher" (same process, simulating a second observer)
     * asks for a DIFFERENT capacity -- should be silently ignored, and
     * ADS_ObserverGetCapacity should still report the ORIGINAL size,
     * proving a caller can actually detect the mismatch now. */
    assert(ADS_ObserverAttach(ADS_ID, 999) == ADS_OK);
    rc = ADS_ObserverGetCapacity(ADS_ID, &cap);
    assert(rc == ADS_OK && cap == 16);
    printf("[PASS] second attach(hint=999) did not change capacity -- still %llu (mismatch correctly detectable)\n",
           (unsigned long long)cap);

    /* ── Test 2: send_seq correlation under rapid reuse + real drops ── */
    /* Send 40 SEND+CONSUME round trips to the SAME address (0, 50) --
     * far more than the 16-slot ring can hold, guaranteeing real,
     * confirmed drops. */
    for (int i = 0; i < 40; i++) {
        char val[32];
        snprintf(val, sizeof(val), "round-%d", i);
        int32_t src = ADS_Send(ADS_ID, 1, 2, 0, 50, "call", "corr.test", "Text", "k", val, (uint32_t)strlen(val));
        assert(src >= 0);
        ADSMessage msg;
        assert(ADS_Receive(ADS_ID, 0, 50, &msg) == ADS_OK);
        ADS_FreeMessage(&msg);
    }
    printf("sent+consumed 40 rapid round trips on the SAME address (0,50), 16-slot ring\n");

    /* Now read everything the ring still holds (only the LAST ~16
     * events survive -- older ones were overwritten, `dropped` should
     * be nonzero) and verify EVERY CONSUMED event's send_seq points to
     * an ACTUAL SEND event also present with a matching seq, and that
     * SEND event's own address/fn matches. This is the real proof: a
     * naive by-address pairing (assume the Nth CONSUMED pairs with the
     * Nth SEND in read order) would work fine WITHOUT drops but silently
     * mispair the moment any drop happens -- send_seq must not care. */
    ADSEvent buf[64];
    uint64_t dropped = 0;
    int n = ADS_ObserverReadEvents(ADS_ID, 0, buf, 64, &dropped);
    assert(n >= 0);
    printf("ObserverReadEvents: got %d events, dropped=%llu (nonzero dropped is EXPECTED and required for this test)\n",
           n, (unsigned long long)dropped);
    assert(dropped > 0); /* the whole point -- prove this under REAL drops, not a clean run */

    /* Build a quick seq->event lookup among what we got. */
    int checked = 0;
    for (int i = 0; i < n; i++) {
        if (buf[i].kind != 2 /* ADS_EVENT_CONSUMED */) continue;
        assert(buf[i].send_seq != ADS_EVENT_SEND_SEQ_UNKNOWN);
        /* Find the SEND event with seq == this CONSUMED's send_seq
         * among what we have (it may have been overwritten/dropped --
         * that's fine, we just check consistency wherever both are
         * still present). */
        for (int j = 0; j < n; j++) {
            if (buf[j].kind == 1 /* ADS_EVENT_SEND */ && buf[j].seq == buf[i].send_seq) {
                /* Found the actual matching SEND -- verify it's for the
                 * SAME address and carries the SAME value as what this
                 * CONSUMED event reports, proving the correlation is
                 * correct, not coincidental. */
                assert(buf[j].dbid == buf[i].dbid && buf[j].drid == buf[i].drid);
                assert(buf[j].value_len == buf[i].value_len);
                assert(memcmp(buf[j].value, buf[i].value, buf[j].captured_len) == 0);
                checked++;
                break;
            }
        }
    }
    printf("[PASS] verified %d CONSUMED events' send_seq against their real matching SEND event "
           "(value bytes identical) -- correct correlation under real drops\n", checked);
    assert(checked > 0);

    ADS_Destroy(ADS_ID);
    printf("\nALL CHECKS PASSED\n");
    return 0;
}
