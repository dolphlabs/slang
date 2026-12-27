/* Calls a library that leaves shared cycles behind, from two threads, and
 * stops it while there are some to collect. With "bound", also checks that
 * memory stayed low: uncollected, they come to over 20 MB. */
#include "cycles.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>

static void *calls(void *arg) {
    int *bad = arg;
    for (int i = 0; i < 100; i++)
        if (cycles_make(1000) != 1000)
            *bad = 1;
    return NULL;
}

int main(int argc, char **argv) {
    pthread_t th;
    int bad1 = 0, bad2 = 0;
    pthread_create(&th, NULL, calls, &bad1);
    calls(&bad2);
    pthread_join(th, NULL);
    cycles_stop();
    if (bad1 || bad2) {
        printf("wrong result\n");
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "bound")) {
        struct rusage r;
        getrusage(RUSAGE_SELF, &r);
        long kb = r.ru_maxrss;
#ifdef __APPLE__
        kb /= 1024;
#endif
        if (kb > 16384) {
            printf("%ld KB used\n", kb);
            return 1;
        }
    }
    printf("ok\n");
    return 0;
}
