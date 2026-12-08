/* hello_c.c -- half of the two-language Hello World (the other half is
 * hello.py). C creates the region, says hello to participant 1 at address
 * 1:1, then waits for the reply that Python puts at 1:2.
 *
 *   gcc -std=gnu11 -Iinclude -o hello_c examples/hello_c.c -Lbuild -lads -Wl,-rpath,build
 *   ./hello_c &  python3 examples/hello.py build/libads.so
 */
#include <stdio.h>
#include <unistd.h>
#include "ads.h"

int main(void) {
    if (ADS_Create(7, ADS_MODE_DYNAMIC, 0) != ADS_OK) { fprintf(stderr, "create failed (stale /dev/shm/ads_7_*?)\n"); return 1; }
    ADS_Send(7, /*to*/1, /*from*/0, /*dbid:drid*/1, 1, "greet", "hello", "string", "msg", "Hello from C", 13);
    printf("C: sent greeting to 1:1\n");
    ADSMessage m;
    while (ADS_Receive(7, 1, 2, &m) != ADS_OK) usleep(1000);     /* poll for Python's reply at 1:2 */
    printf("C: got reply: %s\n", (char *)m.value);
    ADS_FreeMessage(&m);
    ADS_Destroy(7);                      /* detach; the last process out removes the shared memory */
    return 0;
}
