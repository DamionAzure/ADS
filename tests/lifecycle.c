#include <stdio.h>
#include <string.h>
#include "ads.h"

static void check(int cond, const char *what) {
    printf("[%s] %s\n", cond ? "OK" : "FAIL", what);
}

int main(void) {
    int64_t id = 950;

    /* 1. first create succeeds */
    int rc = ADS_Create(id, ADS_MODE_STATIC, 64 * 1024);
    check(rc == ADS_OK, "first ADS_Create succeeds");

    /* 2. same-process re-create is a harmless no-op, NOT an error */
    rc = ADS_Create(id, ADS_MODE_STATIC, 64 * 1024);
    check(rc == ADS_OK, "same-process re-create is idempotent");

    /* 3. Attach (even from the same process) succeeds and doesn't fight
     *    with the local handle */
    rc = ADS_Attach(id);
    check(rc == ADS_OK, "ADS_Attach on an id we already hold is fine");

    /* 4. Attach on a nonexistent id fails cleanly */
    rc = ADS_Attach(88888);
    check(rc == ADS_ERR_NOT_FOUND, "ADS_Attach on an id nobody created fails");

    /* 5. destroy it -- refcount is only bumped for genuinely new OS-level
     *    attachments; steps 2 and 3 above were same-process idempotent
     *    no-ops (short-circuited to the existing local handle) so they
     *    did NOT bump it again. One ADS_Destroy is enough to release it. */
    rc = ADS_Destroy(id);
    check(rc == ADS_OK, "first ADS_Destroy succeeds");

    /* 6. id should be free again now -- fresh create must succeed and the
     *    region must be genuinely fresh (not leftover state) */
    rc = ADS_Create(id, ADS_MODE_DYNAMIC, 0);
    check(rc == ADS_OK, "ADS_Create succeeds again after full destroy");

    ADSMessage out;
    rc = ADS_Receive(id, 5, 5, &out);
    check(rc == ADS_ERR_EMPTY, "freshly re-created region has no stale messages");

    ADS_Destroy(id);
    printf("done\n");
    return 0;
}
