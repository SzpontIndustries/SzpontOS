#include <stdlib.h>

extern int __cxa_atexit(void (*destructor)(void *), void *arg, void *dso);

static void invoke(void *arg) {
    ((void (*)(void))arg)();
}

/* C and C++ callbacks share one reverse registration order. */
int atexit(void (*function)(void)) {
    return function ? __cxa_atexit(invoke, (void *)function, NULL) : -1;
}
