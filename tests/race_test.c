#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include "ads.h"

/* Hammers exactly the race the local_refcount fix closes: one thread
 * repeatedly Sends/Receives on a region while ANOTHER thread repeatedly
 * Destroys and re-Creates the SAME id concurrently. Before the fix, a
 * Destroy() landing while a Send()/Receive() was mid-dereference of the
 * ADSRegion* would munmap/free it out from under the worker thread --
 * a genuine use-after-free. */

#include <stdatomic.h>
static atomic_int stop = 0;
static const int64_t ID = 12345;

static void *worker_thread(void *arg) {
    (void)arg;
    int local_ok = 0, local_notfound = 0;
    while (!atomic_load(&stop)) {
        int32_t a = ADS_Send(ID, 1, 0, 3, 3, "v", "f", "t", "race", "x", 2);
        if (a >= 0) {
            ADSMessage out;
            int rc = ADS_Receive(ID, 3, 3, &out);
            if (rc == ADS_OK) { ADS_FreeMessage(&out); local_ok++; }
        } else {
            local_notfound++; /* region was mid-destroy/not-yet-recreated, expected sometimes */
        }
    }
    printf("worker: %d successful send+receive cycles, %d not-found (expected during destroy windows)\n",
           local_ok, local_notfound);
    return NULL;
}

static void *destroyer_thread(void *arg) {
    (void)arg;
    int cycles = 0;
    while (!atomic_load(&stop)) {
        ADS_Destroy(ID);
        ADS_Create(ID, ADS_MODE_DYNAMIC, 0);
        cycles++;
    }
    printf("destroyer: %d destroy+recreate cycles\n", cycles);
    return NULL;
}

int main(void) {
    ADS_Create(ID, ADS_MODE_DYNAMIC, 0);

    pthread_t workers[4], destroyer;
    for (int i = 0; i < 4; i++) pthread_create(&workers[i], NULL, worker_thread, NULL);
    pthread_create(&destroyer, NULL, destroyer_thread, NULL);

    sleep(3); /* let them hammer each other for a few seconds */
    atomic_store(&stop, 1);

    for (int i = 0; i < 4; i++) pthread_join(workers[i], NULL);
    pthread_join(destroyer, NULL);

    ADS_Destroy(ID);
    printf("race test completed without crashing\n");
    return 0;
}
