#include <stdio.h>
#include "ads.h"
int main(void) {
    ADS_Create(5050, ADS_MODE_DYNAMIC, 0);
    printf("crash_sim: created and attached, now exiting WITHOUT calling ADS_Destroy\n");
    return 0; /* simulates a crash: process just dies, no cleanup */
}
