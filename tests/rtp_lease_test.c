#include <stdio.h>
#include <unistd.h>
#include "ads.h"

static void check(int cond, const char *what) { printf("[%s] %s\n", cond ? "OK" : "FAIL", what); }

int main(void) {
    int64_t id = 3030;
    ADS_Create(id, ADS_MODE_DYNAMIC, 0);

    uint8_t ALIVE = 10, DEAD = 20;

    /* ALIVE will "renew" (re-reserve) periodically; DEAD reserves once
     * and never comes back -- simulating a crashed/disconnected client. */
    ADS_ReserveRange(id, 0, 0, 9, ALIVE);
    ADS_ReserveRange(id, 1, 0, 9, DEAD);

    usleep(150000); /* 150ms */
    ADS_ReserveRange(id, 0, 0, 9, ALIVE); /* renew */

    usleep(150000); /* another 150ms -- DEAD is now 300ms stale, ALIVE only 150ms */
    ADS_ReserveRange(id, 0, 0, 9, ALIVE); /* renew again */

    usleep(150000); /* DEAD now ~450ms stale, ALIVE only ~150ms since last renewal */

    /* Sweep with a 250ms timeout: DEAD's lease (never renewed, ~450ms
     * old) should be released; ALIVE's (renewed ~150ms ago) should not. */
    int released = ADS_SweepReservations(id, 250000000ULL /* 250ms in ns */);
    printf("swept %d stale addresses\n", released);
    check(released == 10, "exactly DEAD's 10 addresses were released (0-9 in dbid 1)");

    int16_t owner;
    ADS_GetOwner(id, 0, 5, &owner);
    check(owner == ALIVE, "ALIVE's renewed reservation survived the sweep");
    ADS_GetOwner(id, 1, 5, &owner);
    check(owner == -1, "DEAD's stale reservation was released by the sweep");

    /* DEAD's block is now free for someone else to claim */
    int rc = ADS_ReserveRange(id, 1, 0, 9, ALIVE);
    check(rc == ADS_OK, "the swept-clean block can be claimed by someone else afterward");

    ADS_Destroy(id);
    printf("done\n");
    return 0;
}
