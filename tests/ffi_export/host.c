#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int32_t on_item(int32_t n, const char *name);
int check_item(int32_t n, int32_t *out, char **err);

int32_t host_run(int32_t n) {
    int32_t s = 0;
    for (int32_t i = 0; i < n; i++)
        s += on_item(i, "ab");
    return s;
}

static void *thread(void *arg) {
    int32_t *n = arg;
    *n = host_run(*n);
    return NULL;
}

int32_t host_thread(int32_t n) {
    pthread_t t;
    pthread_create(&t, NULL, thread, &n);
    pthread_join(t, NULL);
    return n;
}

bool host_err(void) {
    int32_t out = 0;
    char *err = NULL;
    bool good = check_item(4, &out, &err) == 0 && out == 25 && !err;
    good = good && check_item(0, &out, &err) == 1 && !strcmp(err, "zero");
    free(err);
    good = good && check_item(-1, &out, &err) == 1 && strstr(err, "negative");
    free(err);
    return good;
}
