/* Loaded into the test client on Linux. The TLS library then takes a connection that has closed for one that has ended, as LibreSSL and OpenSSL 1.1 do, and leaves it to its callers to tell the difference. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

enum { SSL_ERROR_SSL = 1, SSL_ERROR_ZERO_RETURN = 6, UNEXPECTED_EOF = 294 };
static atomic_long called;

int SSL_get_error(const void *ssl, int rc) {
    called++;
    int error = ((int (*)(const void *, int))dlsym(RTLD_NEXT, "SSL_get_error"))(ssl, rc);
    unsigned long (*last)(void) = (unsigned long (*)(void))dlsym(RTLD_DEFAULT, "ERR_peek_last_error");
    if (error != SSL_ERROR_SSL || !last || (last() & 0x7fffff) != UNEXPECTED_EOF) return error;
    ((void (*)(void))dlsym(RTLD_DEFAULT, "ERR_clear_error"))();
    return SSL_ERROR_ZERO_RETURN;
}

__attribute__((destructor)) static void verify(void) {
    if (called == 0) {
        fprintf(stderr, "FAIL  blunt.c SSL_get_error interposer was never called\n");
        _exit(1);
    }
    printf("ok    blunt.c intercepted SSL_get_error (%ld calls)\n", (long)called);
    fflush(stdout);
}
