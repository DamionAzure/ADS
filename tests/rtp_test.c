#include <stdio.h>
#include <string.h>
#include "ads.h"

static void check(int cond, const char *what) { printf("[%s] %s\n", cond ? "OK" : "FAIL", what); }

int main(void) {
    int64_t id = 2521;
    ADS_Create(id, ADS_MODE_DYNAMIC, 0);

    uint8_t PLAYER = 42, ENGINE = 99;

    /* 1. Reserve DBID 0, seats 0-49 for PLAYER */
    int rc = ADS_ReserveRange(id, 0, 0, 49, PLAYER);
    check(rc == ADS_OK, "reserve DBID 0 seats 0-49 for player");

    /* 2. Same owner re-reserving (even overlapping) is a harmless no-op */
    rc = ADS_ReserveRange(id, 0, 10, 20, PLAYER);
    check(rc == ADS_OK, "same-owner overlapping re-reserve is a no-op, not an error");

    /* 3. A different owner trying to grab ANY overlapping range fails,
     *    all-or-nothing (seat 30 is player's, seat 60 isn't -- the WHOLE
     *    request must fail, seat 60 must NOT get claimed either) */
    rc = ADS_ReserveRange(id, 0, 30, 60, ENGINE);
    check(rc == ADS_ERR_ALREADY_EXISTS, "different owner's overlapping reserve is rejected");
    int16_t owner60 = -99;
    ADS_GetOwner(id, 0, 60, &owner60);
    check(owner60 == -1, "all-or-nothing: seat 60 was NOT claimed by the failed partial-overlap request");

    /* 4. A different owner CAN reserve a genuinely non-overlapping range */
    rc = ADS_ReserveRange(id, 0, 50, 99, ENGINE);
    check(rc == ADS_OK, "non-overlapping range reserves fine for a different owner");

    /* 5. GetOwner reports correctly */
    int16_t o;
    ADS_GetOwner(id, 0, 25, &o);
    check(o == PLAYER, "GetOwner reports the player for seat 25");
    ADS_GetOwner(id, 0, 75, &o);
    check(o == ENGINE, "GetOwner reports the engine for seat 75");
    ADS_GetOwner(id, 0, 200, &o);
    check(o == -1, "GetOwner reports unreserved for seat 200");

    /* 6. THE KEY BEHAVIOR: auto-assign from the ENGINE must never land
     *    inside the player's reserved 0-49 block, even though those seats
     *    are all completely FREE (unoccupied) right now. */
    int violations = 0;
    for (int i = 0; i < 40; i++) {
        int32_t a = ADS_Send(id, 1, ENGINE, 0, 0, "v","f","t","engine-auto","x",2);
        if (a < 0) continue;
        int addr_dbid = (a >> 8) & 0xFF, addr_drid = a & 0xFF;
        if (addr_dbid == 0 && addr_drid <= 49) violations++;
    }
    check(violations == 0, "40 engine auto-assigns: zero landed inside the player's reserved block");

    /* 7. But an EXPLICIT send from anyone INTO the reserved block still
     *    works normally -- reservation is not access control. */
    int32_t a = ADS_Send(id, PLAYER, ENGINE, 0, 5, "v","f","t","direct-to-player","hi",3);
    check(a == ((0 << 8) | 5), "explicit send from ENGINE straight into player's reserved seat 5 still works");
    ADSMessage out;
    int rrc = ADS_Receive(id, 0, 5, &out);
    check(rrc == ADS_OK, "player can receive the message the engine explicitly delivered into their reserved seat");
    ADS_FreeMessage(&out);

    /* 8. Release: only give back what you own */
    rc = ADS_ReleaseRange(id, 0, 0, 99, PLAYER); /* overlaps engine's 50-99 too */
    check(rc == ADS_OK, "release call succeeds");
    ADS_GetOwner(id, 0, 25, &o);
    check(o == -1, "player's seat 25 released");
    ADS_GetOwner(id, 0, 75, &o);
    check(o == ENGINE, "engine's seat 75 untouched by player's release (only gives back your own)");

    ADS_Destroy(id);
    printf("done\n");
    return 0;
}
