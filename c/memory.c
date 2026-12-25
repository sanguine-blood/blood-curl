#include "shim.h"

#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#define usable_size malloc_size
#else
#include <malloc.h>
#define usable_size malloc_usable_size
#endif

/* Called through a volatile pointer, memset cannot be optimised away before a free. */
static void *(*const volatile fill)(void *, int, size_t) = memset;

void bc_wipe(void *p, size_t n) {
    if (p && n > 0) fill(p, 0, n);
}

void bc_wipe_free(void *p, size_t n) {
    if (!p) return;
    bc_wipe(p, n);
    free(p);
}

CURLcode bc_text_copy(const uint8_t *text, size_t n, char **out) {
    if (n == SIZE_MAX) return CURLE_OUT_OF_MEMORY;
    if (n > 0 && memchr(text, 0, n)) return CURLE_BAD_FUNCTION_ARGUMENT;
    char *copy = malloc(n + 1);
    if (!copy) return CURLE_OUT_OF_MEMORY;
    if (n > 0) memcpy(copy, text, n);
    copy[n] = '\0';
    *out = copy;
    return CURLE_OK;
}

/* realloc could leave the old bytes behind, so growing copies by hand. */
static bool buffer_grow(bc_buffer *b, size_t unread, size_t need) {
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < need) cap *= 2;
    uint8_t *bytes = malloc(cap);
    if (!bytes) return false;
    if (unread > 0) memcpy(bytes, b->bytes + b->at, unread);
    bc_wipe_free(b->bytes, b->cap);
    *b = (bc_buffer){.bytes = bytes, .len = unread, .cap = cap};
    return true;
}

bool bc_buffer_add(bc_buffer *b, const void *bytes, size_t n) {
    if (n == 0) return true;
    size_t unread = b->len - b->at;
    if (n > SIZE_MAX / 4 - unread) return false;
    if (n > b->cap - b->len) {
        if (unread + n > b->cap) {
            if (!buffer_grow(b, unread, unread + n)) return false;
        } else {
            memmove(b->bytes, b->bytes + b->at, unread);
            b->at = 0;
            b->len = unread;
        }
    }
    memcpy(b->bytes + b->len, bytes, n);
    b->len += n;
    return true;
}

size_t bc_buffer_take(bc_buffer *b, uint8_t *out, size_t cap) {
    size_t n = b->len - b->at;
    if (n > cap) n = cap;
    if (n > 0) memcpy(out, b->bytes + b->at, n);
    b->at += n;
    if (b->at == b->len) bc_buffer_reset(b);
    return n;
}

void bc_buffer_reset(bc_buffer *b) {
    b->at = 0;
    b->len = 0;
}

void bc_buffer_free(bc_buffer *b) {
    bc_wipe_free(b->bytes, b->cap);
    *b = (bc_buffer){0};
}

/* curl keeps copies of request headers, bodies and proxy passwords in its own buffers. Wiping whatever it frees covers them all. */
static void curl_free_wiped(void *p) {
    if (p) bc_wipe_free(p, usable_size(p));
}

static void *curl_realloc_wiped(void *old, size_t n) {
    if (!old) return malloc(n);
    size_t held = usable_size(old);
    if (n <= held) return old;
    void *grown = malloc(n);
    if (!grown) return NULL;
    memcpy(grown, old, held);
    bc_wipe_free(old, held);
    return grown;
}

CURLcode bc_wiping_init(void) {
    return curl_global_init_mem(CURL_GLOBAL_DEFAULT, malloc, curl_free_wiped, curl_realloc_wiped, strdup, calloc);
}
