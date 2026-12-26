#include "shim.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define VERIFY_PEER 1
#define RECEIVED_SHUTDOWN 2
typedef void ssl;
typedef void ssl_ctx;
typedef void store_ctx;
typedef int verify_fn(int ok, store_ctx *c);

/* What is needed of OpenSSL or LibreSSL, for which macOS has no headers. */
static struct {
    int (*get_shutdown)(const ssl *);
    void (*get_alpn)(const ssl *, const unsigned char **name, unsigned *n);
    void (*set_verify)(ssl_ctx *, int, verify_fn *);
    int (*get_error)(store_ctx *);
    void (*set_error)(store_ctx *, int);
    const char *(*error_text)(long);
} tls;

/* Finds the functions in the library that libcurl itself uses, since the program may have loaded another one. On macOS two-level namespaces bind curl_easy_init to our linked image; on Linux RTLD_DEFAULT avoids non-PIE PLT stubs, and serves as the fallback for static links. */
static void find_functions(void) {
    Dl_info curl;
    void *library = NULL;
#ifdef __APPLE__
    if (dladdr((const void *)curl_easy_init, &curl) && curl.dli_fname) library = dlopen(curl.dli_fname, RTLD_LAZY | RTLD_NOLOAD);
#else
    void *sym = dlsym(RTLD_DEFAULT, "curl_easy_init");
    if (dladdr(sym ? sym : (const void *)curl_easy_init, &curl) && curl.dli_fname) library = dlopen(curl.dli_fname, RTLD_LAZY | RTLD_NOLOAD);
#endif
    if (!library) library = RTLD_DEFAULT;
    *(void **)&tls.get_shutdown = dlsym(library, "SSL_get_shutdown");
    *(void **)&tls.get_alpn = dlsym(library, "SSL_get0_alpn_selected");
    *(void **)&tls.set_verify = dlsym(library, "SSL_CTX_set_verify");
    *(void **)&tls.get_error = dlsym(library, "X509_STORE_CTX_get_error");
    *(void **)&tls.set_error = dlsym(library, "X509_STORE_CTX_set_error");
    *(void **)&tls.error_text = dlsym(library, "X509_verify_cert_error_string");
}

static pthread_once_t found = PTHREAD_ONCE_INIT;

/* The TLS connection that `t` is on, or NULL. */
static ssl *session_of(const bc_transfer *t) {
    struct curl_tlssessioninfo *session = NULL;
    pthread_once(&found, find_functions);
    bool known = !curl_easy_getinfo(t->easy, CURLINFO_TLS_SSL_PTR, &session) && session && session->backend == CURLSSLBACKEND_OPENSSL;
    return known ? session->internals : NULL;
}

void bc_tls_meet(bc_transfer *t) {
    t->shares = false;
    t->alpn_known = true;
    struct curl_tlssessioninfo *session = NULL;
    pthread_once(&found, find_functions);
    if (curl_easy_getinfo(t->easy, CURLINFO_TLS_SSL_PTR, &session) || !session || session->backend == CURLSSLBACKEND_NONE) return;
    if (!session->internals) {
        char *scheme = NULL;
        if (!curl_easy_getinfo(t->easy, CURLINFO_SCHEME, &scheme) && scheme && !strcasecmp(scheme, "https")) t->alpn_known = false;
        return;
    }
    if (session->backend != CURLSSLBACKEND_OPENSSL) {
        t->alpn_known = false;
        return;
    }
    curl_easy_setopt(t->easy, CURLOPT_NOPROGRESS, 0L);
    if (!tls.get_alpn) {
        t->alpn_known = false;
        return;
    }
    const unsigned char *protocol = NULL;
    unsigned n = 0;
    tls.get_alpn(session->internals, &protocol, &n);
    t->shares = n == 2 && !memcmp(protocol, "h2", 2);
}

/* Anybody on the way can close a connection under TLS. OpenSSL 3 calls that an error, but LibreSSL and OpenSSL 1.1 leave it to their callers to tell it from the end that a server has signed, and curl does not look. */
void bc_tls_part(bc_transfer *t) {
    ssl *s = session_of(t);
    if (s && tls.get_shutdown) t->torn = !(tls.get_shutdown(s) & RECEIVED_SHUTDOWN);
}

#ifdef __APPLE__

/* Apple's LibreSSL asks the system's trust service about each certificate that its own check turns down with one of these codes, and takes the system's word for it. So a CA file does not keep the system's authorities out. The service is not asked about a code it does not know, so for a transfer that is to go by its CA file alone, HIDDEN is added to them. */
#define HIDDEN 1000
static bool goes_to_the_system(int code) { return code == 2 || code == 10 || (code >= 18 && code <= 21); }

static int on_verify(int ok, store_ctx *c) {
    int code = ok ? 0 : tls.get_error(c);
    if (goes_to_the_system(code)) tls.set_error(c, HIDDEN + code);
    return ok;
}

static CURLcode on_tls(CURL *easy, void *ctx, void *user) {
    (void)easy;
    (void)user;
    tls.set_verify(ctx, VERIFY_PEER, on_verify);
    return CURLE_OK;
}

CURLcode blood_curl_transfer_shun_system(bc_transfer *t) {
    if (!strstr(blood_curl_version(), "LibreSSL")) return CURLE_OK;
    pthread_once(&found, find_functions);
    if (!tls.set_verify || !tls.get_error || !tls.set_error || !tls.error_text) return CURLE_NOT_BUILT_IN;
    return curl_easy_setopt(t->easy, CURLOPT_SSL_CTX_FUNCTION, on_tls);
}

void bc_trust_reveal(bc_transfer *t) {
    if (t->verify < HIDDEN) return;
    t->verify -= HIDDEN;
    snprintf(t->error, sizeof t->error, "SSL certificate problem: %s", tls.error_text(t->verify));
}

#else

CURLcode blood_curl_transfer_shun_system(bc_transfer *t) {
    (void)t;
    return CURLE_OK;
}

void bc_trust_reveal(bc_transfer *t) { (void)t; }

#endif
