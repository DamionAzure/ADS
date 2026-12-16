/* crash_sim.c -- the "process that dies without cleanup" half of crash_survivor.
 *
 *   (no args)  create region 5050, exit without ADS_Destroy      [POSIX: the region outlives the process]
 *   keep       create region 5050, print READY, then keep the region (and this process's
 *              lease) alive until killed. Windows: a named mapping only lives while some
 *              process holds it, so the region needs a keeper.
 *   attach     attach to the existing region and exit without detaching: the simulated crash. */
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
int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";
    if (strcmp(mode, "attach") == 0) {
        int rc = ADS_Attach(5050);
        printf("crash_sim: attached (rc=%d), now exiting WITHOUT detaching\n", rc);
        fflush(stdout);
        return rc == ADS_OK ? 0 : 1;
    }
    ADS_Create(5050, ADS_MODE_DYNAMIC, 0);
    if (strcmp(mode, "keep") == 0) {
        printf("READY\n"); fflush(stdout);
        for (;;) { int n; ADS_GetAttachmentCount(5050, &n); SLEEP_MS(10); }   /* every API call renews our lease */
    }
    printf("crash_sim: created and attached, now exiting WITHOUT calling ADS_Destroy\n");
    return 0; /* simulates a crash: process just dies, no cleanup */
}
