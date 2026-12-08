#include <stdio.h>
#include <string.h>
#include "ads.h"

static void check(int cond, const char *what) { printf("[%s] %s\n", cond ? "OK" : "FAIL", what); }

int main(void) {
    ADS_Create(990, ADS_MODE_DYNAMIC, 0);
    uint8_t DBID = 5, DRID = 5;

    /* Open the channel with a real SEND -- this is the one data payload
     * for this address, and it stays UNCONSUMED (not yet Received) for
     * the entire test below. */
    int32_t a = ADS_Send(990, 2, 1, DBID, DRID, "send", "f", "Text", "k", "important data", (uint32_t)strlen("important data")+1);
    check(a >= 0, "seat opened with one SEND, left unconsumed");

    uint8_t st;
    ADS_GetState(990, DBID, DRID, &st);
    check((st & ADS_ST_OCCUPIED) && !(st & (ADS_ST_PING|ADS_ST_PONG)),
          "state is OCCUPIED, no ping/pong yet");

    /* Many pings and pongs on top of that SAME still-unconsumed SEND --
     * none of these should require the slot to be free, none of them
     * touch the payload. */
    for (int i = 0; i < 5; i++) {
        int rc = ADS_Ping(990, DBID, DRID);
        if (rc != ADS_OK) { check(0, "ping round-trip stayed OK"); break; }
    }
    ADS_GetState(990, DBID, DRID, &st);
    check(st & ADS_ST_PING, "PING flag set after repeated pings");

    for (int i = 0; i < 5; i++) {
        int rc = ADS_Pong(990, DBID, DRID);
        if (rc != ADS_OK) { check(0, "pong round-trip stayed OK"); break; }
    }
    ADS_GetState(990, DBID, DRID, &st);
    check(st & ADS_ST_PONG, "PONG flag set after repeated pongs (liveness confirmed)");
    check(st & ADS_ST_OCCUPIED, "original SEND is STILL sitting there, untouched");

    /* Now actually receive the original SEND -- the real data path,
     * exactly once, exactly as before. */
    ADSMessage out;
    int rc = ADS_Receive(990, DBID, DRID, &out);
    check(rc == ADS_OK && strcmp((char*)out.value, "important data") == 0,
          "the original SEND payload survived all that ping/pong noise untouched");
    ADS_FreeMessage(&out);

    /* Pong on a FREE address should fail -- mirrors Ping's existing rule */
    rc = ADS_Pong(990, DBID, DRID);
    check(rc == ADS_ERR_INVALID_ADDR, "Pong on a now-FREE address correctly rejected");

    ADS_Destroy(990);
    printf("done\n");
    return 0;
}
