#include <stdio.h>
#include "ads.h"

#ifdef _WIN32
#include <windows.h>
static double now_ms(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
#else
#include <time.h>
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
#endif

static void check(int cond, const char *what) { printf("[%s] %s\n", cond ? "OK" : "FAIL", what); }

int main(void) {
    int64_t id = 999;
    ADS_Create(id, ADS_MODE_DYNAMIC, 0);

    double t0 = now_ms();
    int filled = 0;
    for (int dbid = 0; dbid < 256; dbid++) {
        for (int drid = 0; drid < 256; drid++) {
            if (dbid == 0 && drid == 0) continue;
            int32_t a = ADS_Send(id, 1, 0, (uint8_t)dbid, (uint8_t)drid, "v","f","t","k","x",2);
            if (a < 0) { printf("unexpected failure at %d:%d -> %d\n", dbid, drid, a); return 1; }
            filled++;
        }
    }
    double t1 = now_ms();
    printf("filled %d/65536 addresses in %.2fms\n", filled, t1 - t0);

    double t2 = now_ms();
    int32_t a = ADS_Send(id, 1, 0, 0, 0, "v","f","t","needle","found me",9);
    double t3 = now_ms();
    printf("auto-assign in a 99.998%%-full region landed at %d:%d in %.4fms\n", (a>>8)&0xFF, a&0xFF, t3-t2);
    check(a == 0, "found the EXACT needle address 0:0, the only free slot in the whole region");

    double t4 = now_ms();
    int32_t a2 = ADS_Send(id, 1, 0, 0, 0, "v","f","t","overflow","z",2);
    double t5 = now_ms();
    printf("send to a totally full (65536/65536) region rejected in %.4fms\n", t5-t4);
    check(a2 == ADS_ERR_FULL, "totally full region correctly and instantly rejects auto-assign");

    ADS_Destroy(id);
    printf("done\n");
    return 0;
}
