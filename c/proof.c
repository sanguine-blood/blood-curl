#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>

/* Allocates and frees through libcurl, so that the sanitizers see the library at work. */
int proof_has_http2(void) {
    curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
    char *copy = malloc(strlen(v->version) + 1);
    if (!copy) return -1;
    strcpy(copy, v->version);
    int ok = copy[0] >= '0' && copy[0] <= '9' && (v->features & CURL_VERSION_HTTP2) != 0;
    free(copy);
    return ok;
}
