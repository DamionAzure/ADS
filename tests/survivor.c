#include <stdio.h>
#include <unistd.h>
#include "ads.h"

static void check(int cond, const char *what) { printf("[%s] %s\n", cond ? "OK" : "FAIL", what); }

int main(void) {
    int rc = ADS_Attach(5050);
    check(rc == ADS_OK, "survivor can attach to the region the crashed process left behind");

    int count = -1;
    ADS_GetAttachmentCount(5050, &count);
    printf("attachment count: %d\n", count);
    check(count == 2, "two attachments visible: the dead one + this live one");

    /* The dead lease only counts as expired once it is older than the
     * timeout. crash_sim exits right before this runs, so without this
     * wait the sweep legitimately reaps nothing and the test fails. */
    usleep(250 * 1000);
    int reaped = ADS_SweepDeadAttachments(5050, 100000000ULL /* 100ms */);
    printf("reaped %d dead attachment(s)\n", reaped);
    check(reaped == 1, "exactly the crashed process's lease was reaped");

    ADS_GetAttachmentCount(5050, &count);
    check(count == 1, "only the survivor's own attachment remains");

    ADS_Destroy(5050);
    printf("done\n");
    return 0;
}
