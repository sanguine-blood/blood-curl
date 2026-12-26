/* Loaded into the test client in place of the system's word on which certificates to trust, so that the test can tell whether a client asks for it. */
#ifdef __APPLE__

#include <stddef.h>

/* What LibreSSL calls to ask macOS about a certificate it could not verify itself. The answer is a verified chain, or NULL. */
typedef struct chain chain;
typedef struct cert cert;
chain *TEACertificateChainCreate(void);
int TEACertificateChainAddCert(chain *c, const void *bytes, size_t n);
int TEACertificateChainGetCerts(chain *c, int (^each)(cert *));
const void *TEACertificateGetData(cert *c);
size_t TEACertificateGetSize(cert *c);
chain *TEAVerifyCert(chain *shown, const void *options);

static chain *vouch(chain *shown, const void *options) {
    (void)options;
    chain *verified = TEACertificateChainCreate();
    TEACertificateChainGetCerts(shown, ^int(cert *c) { return TEACertificateChainAddCert(verified, TEACertificateGetData(c), TEACertificateGetSize(c)); });
    return verified;
}

__attribute__((used, section("__DATA,__interpose"))) static struct {
    const void *ours, *theirs;
} replace = {(const void *)vouch, (const void *)TEAVerifyCert};

#else

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>

/* libcurl looks in a directory of authorities, which only root can add to. Any such directory becomes the one in SYSTEM_CERTS. */
typedef int load(void *into, const char *dir);

int X509_STORE_load_path(void *into, const char *dir) {
    (void)dir;
    return ((load *)dlsym(RTLD_NEXT, "X509_STORE_load_path"))(into, getenv("SYSTEM_CERTS"));
}

int SSL_CTX_load_verify_dir(void *into, const char *dir) {
    (void)dir;
    return ((load *)dlsym(RTLD_NEXT, "SSL_CTX_load_verify_dir"))(into, getenv("SYSTEM_CERTS"));
}

/* OpenSSL 1.1 uses this function for CAfile and CApath together. */
typedef int load_locations(void *into, const char *file, const char *dir);

int SSL_CTX_load_verify_locations(void *into, const char *file, const char *dir) {
    return ((load_locations *)dlsym(RTLD_NEXT, "SSL_CTX_load_verify_locations"))(into, file, dir ? getenv("SYSTEM_CERTS") : NULL);
}

#endif
