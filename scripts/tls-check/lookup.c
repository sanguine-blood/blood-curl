/* Loaded into the test client. Looking up `hangs.test` takes two seconds, and then leads back to this machine. With NO_QUICK_EXIT set, libcurl does not know that option, like the releases before 7.87. */
#define _GNU_SOURCE
#include <curl/curl.h>
#include <dlfcn.h>
#include <netdb.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int look_up(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out);
typedef const struct curl_easyoption *find_option(const char *name);
static atomic_long slowed_lookup;
static atomic_long blocked_quick_exit;

static int slow_look_up(look_up *real, const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out) {
    if (name && !strcmp(name, "hangs.test")) {
        slowed_lookup++;
        sleep(2);
        name = "127.0.0.1";
    }
    return real(name, service, hints, out);
}

static const struct curl_easyoption *old_option(find_option *real, const char *name) {
    if (getenv("NO_QUICK_EXIT") && !strcmp(name, "QUICK_EXIT")) {
        blocked_quick_exit++;
        return NULL;
    }
    return real(name);
}

__attribute__((destructor)) static void verify(void) {
    if (slowed_lookup == 0) {
        fprintf(stderr, "FAIL  lookup.c never intercepted getaddrinfo\n");
        _exit(1);
    }
    if (getenv("NO_QUICK_EXIT") && blocked_quick_exit == 0) {
        fprintf(stderr, "FAIL  lookup.c never intercepted QUICK_EXIT under NO_QUICK_EXIT=1\n");
        _exit(1);
    }
    printf("ok    lookup.c intercepted getaddrinfo (%ld calls)\n", (long)slowed_lookup);
    if (getenv("NO_QUICK_EXIT")) printf("ok    lookup.c blocked QUICK_EXIT (%ld calls)\n", (long)blocked_quick_exit);
    fflush(stdout);
}

#ifdef __APPLE__

static int our_look_up(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out) { return slow_look_up(getaddrinfo, name, service, hints, out); }

static const struct curl_easyoption *our_option(const char *name) { return old_option(curl_easy_option_by_name, name); }

__attribute__((used, section("__DATA,__interpose"))) static struct {
    const void *ours, *theirs;
} replace[] = {{(const void *)our_look_up, (const void *)getaddrinfo}, {(const void *)our_option, (const void *)curl_easy_option_by_name}};

#else

int getaddrinfo(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out) {
    return slow_look_up((look_up *)dlsym(RTLD_NEXT, "getaddrinfo"), name, service, hints, out);
}

const struct curl_easyoption *curl_easy_option_by_name(const char *name) { return old_option((find_option *)dlsym(RTLD_NEXT, "curl_easy_option_by_name"), name); }

#endif
