/* Loaded into the test client, for which libcurl is a release from before 7.80 then. */
#define _GNU_SOURCE
#include <curl/curl.h>
#include <dlfcn.h>

typedef curl_version_info_data *describe(CURLversion age);

static curl_version_info_data *describe_old(describe *real, CURLversion age) {
    static curl_version_info_data old;
    old = *real(age);
    old.version_num = 0x074f01;
    return &old;
}

#ifdef __APPLE__

static curl_version_info_data *ours(CURLversion age) { return describe_old(curl_version_info, age); }

__attribute__((used, section("__DATA,__interpose"))) static struct {
    const void *ours, *theirs;
} replace = {(const void *)ours, (const void *)curl_version_info};

#else

curl_version_info_data *curl_version_info(CURLversion age) { return describe_old((describe *)dlsym(RTLD_NEXT, "curl_version_info"), age); }

#endif
