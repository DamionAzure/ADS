#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif
#include "ads.h"

static void check(int cond, const char *what) { printf("[%s] %s\n", cond ? "OK" : "FAIL", what); }

/* argv[1] == "keeper": a separate live process also holds the region (Windows needs one so the region
 * survives the crashed process), so one more attachment is visible and survives the sweep. */
int main(int argc, char **argv) {
    int keeper = argc > 1 && strcmp(argv[1], "keeper") == 0;
    int base = keeper ? 3 : 2;
    int rc = ADS_Attach(5050);
    check(rc == ADS_OK, "survivor can attach to the region the crashed process left behind");

    int count = -1;
    ADS_GetAttachmentCount(5050, &count);
    printf("attachment count: %d\n", count);
    check(count == base, keeper ? "three attachments visible: the keeper + the dead one + this live one"
                                : "two attachments visible: the dead one + this live one");

    /* The dead lease only counts as expired once it is older than the
     * timeout. crash_sim exits right before this runs, so without this
     * wait the sweep legitimately reaps nothing and the test fails. */
    SLEEP_MS(250);
    int reaped = ADS_SweepDeadAttachments(5050, 100000000ULL /* 100ms */);
    printf("reaped %d dead attachment(s)\n", reaped);
    check(reaped == 1, "exactly the crashed process's lease was reaped");

    ADS_GetAttachmentCount(5050, &count);
    check(count == base - 1, keeper ? "only the keeper and the survivor remain" : "only the survivor's own attachment remains");

    ADS_Destroy(5050);
    printf("done\n");
    return 0;
}
