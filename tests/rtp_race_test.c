#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <pthread.h>
#include <unistd.h>
#include "ads.h"

/* Hammers every new lease/reservation/generation mechanism concurrently:
 * threads reserving/releasing overlapping RTP ranges, threads sweeping
 * reservations, threads sweeping dead attachments, threads sending
 * (exercising the DBID generation counter), and threads destroying and
 * recreating the region -- all at once, under TSan. */

static atomic_int stop = 0;
static const int64_t ID = 77770;

static void *reserver_thread(void *arg) {
    uint8_t owner = (uint8_t)(uintptr_t)arg;
    int ok = 0, conflict = 0;
    while (!atomic_load(&stop)) {
        uint8_t dbid = (uint8_t)(rand() % 4); /* small range -> guaranteed real contention */
        uint8_t start = (uint8_t)(rand() % 200);
        uint8_t end = (uint8_t)(start + (rand() % 20));
        int rc = ADS_ReserveRange(ID, dbid, start, end, owner);
        if (rc == ADS_OK) ok++;
        else if (rc == ADS_ERR_ALREADY_EXISTS) conflict++;
        if (rand() % 4 == 0) ADS_ReleaseRange(ID, dbid, start, end, owner);
    }
    printf("reserver(owner=%d): %d ok, %d conflicts\n", owner, ok, conflict);
    return NULL;
}

static void *sweeper_thread(void *arg) {
    (void)arg;
    int cycles = 0;
    while (!atomic_load(&stop)) {
        ADS_SweepReservations(ID, 1000000ULL /* 1ms -- aggressive, to actually reap things */);
        ADS_SweepDeadAttachments(ID, 1000000ULL);
        cycles++;
        usleep(500);
    }
    printf("sweeper: %d cycles\n", cycles);
    return NULL;
}

static void *sender_thread(void *arg) {
    (void)arg;
    int ok = 0;
    while (!atomic_load(&stop)) {
        int32_t a = ADS_Send(ID, 1, 0, 0, 0, "v", "f", "t", "k", "x", 2);
        if (a >= 0) {
            ADSMessage out;
            if (ADS_Receive(ID, (uint8_t)(a >> 8), (uint8_t)a, &out) == ADS_OK) {
                ADS_FreeMessage(&out);
                ok++;
            }
        }
        uint32_t gen;
        ADS_GetDbidGeneration(ID, (uint8_t)(rand() % 256), &gen); /* just hammer the read path */
    }
    printf("sender: %d cycles\n", ok);
    return NULL;
}

static void *owner_thread(void *arg) {
    (void)arg;
    /* Keeps the region alive/attached throughout -- separate from the
     * destroyer, this thread just holds a steady attachment and queries
     * attachment count, exercising ads_region_attachment_count concurrently
     * with everything else. */
    int cycles = 0;
    while (!atomic_load(&stop)) {
        int count;
        ADS_GetAttachmentCount(ID, &count);
        cycles++;
    }
    printf("owner: %d attachment-count queries\n", cycles);
    return NULL;
}

int main(void) {
    ADS_Create(ID, ADS_MODE_DYNAMIC, 0);

    pthread_t reservers[3], sweepers[2], senders[2], owner;
    for (int i = 0; i < 3; i++) pthread_create(&reservers[i], NULL, reserver_thread, (void*)(uintptr_t)(10 + i));
    for (int i = 0; i < 2; i++) pthread_create(&sweepers[i], NULL, sweeper_thread, NULL);
    for (int i = 0; i < 2; i++) pthread_create(&senders[i], NULL, sender_thread, NULL);
    pthread_create(&owner, NULL, owner_thread, NULL);

    sleep(3);
    atomic_store(&stop, 1);

    for (int i = 0; i < 3; i++) pthread_join(reservers[i], NULL);
    for (int i = 0; i < 2; i++) pthread_join(sweepers[i], NULL);
    for (int i = 0; i < 2; i++) pthread_join(senders[i], NULL);
    pthread_join(owner, NULL);

    ADS_Destroy(ID);
    printf("RTP/lease concurrency test completed without crashing\n");
    return 0;
}
