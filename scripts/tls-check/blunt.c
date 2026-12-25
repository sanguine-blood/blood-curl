/* Loaded into the test client on Linux. The TLS library then takes a connection that has closed for one that has ended, as LibreSSL and OpenSSL 1.1 do, and leaves it to its callers to tell the difference. */
#define _GNU_SOURCE
#include <dlfcn.h>

enum { SSL_ERROR_SSL = 1, SSL_ERROR_ZERO_RETURN = 6, UNEXPECTED_EOF = 294 };

int SSL_get_error(const void *ssl, int rc) {
    int error = ((int (*)(const void *, int))dlsym(RTLD_NEXT, "SSL_get_error"))(ssl, rc);
    unsigned long (*last)(void) = (unsigned long (*)(void))dlsym(RTLD_DEFAULT, "ERR_peek_last_error");
    if (error != SSL_ERROR_SSL || !last || (last() & 0x7fffff) != UNEXPECTED_EOF) return error;
    ((void (*)(void))dlsym(RTLD_DEFAULT, "ERR_clear_error"))();
    return SSL_ERROR_ZERO_RETURN;
}
