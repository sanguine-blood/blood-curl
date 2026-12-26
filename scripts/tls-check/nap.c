/* Loaded into the test client. Whenever that asks how long the computer has been running, another hour has gone by in which it slept. */
#define _GNU_SOURCE
#include <stdatomic.h>
#include <time.h>

static void sleep_an_hour(struct timespec *t) {
    static atomic_int times;
    t->tv_sec += 3600 * ++times;
}

#ifdef __APPLE__

#include <dlfcn.h>
#include <string.h>

/* libcurl measures its own time limits with the same clock, and gets the real one. */
static int nap(clockid_t id, struct timespec *t) {
    int rc = clock_gettime(id, t);
    Dl_info caller;
    if (id == CLOCK_MONOTONIC_RAW && dladdr(__builtin_return_address(0), &caller) && caller.dli_fname && !strstr(caller.dli_fname, "libcurl")) sleep_an_hour(t);
    return rc;
}

__attribute__((used, section("__DATA,__interpose"))) static struct {
    const void *ours, *theirs;
} replace = {(const void *)nap, (const void *)clock_gettime};

#else

#include <sys/syscall.h>
#include <unistd.h>

int clock_gettime(clockid_t id, struct timespec *t) {
    /* The address sanitizer asks for the time before dlsym can find the real function. */
    int rc = (int)syscall(SYS_clock_gettime, id, t);
    if (id == CLOCK_BOOTTIME) sleep_an_hour(t);
    return rc;
}

#endif
