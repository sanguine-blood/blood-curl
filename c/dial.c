#include "shim.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* The ranges that `http.is_private` names, which is what http.ClientFetch goes by, and those in `UNREACHABLE` in address.blood. */
static const struct {
    const char *net;
    int bits;
} not_public[] = {
    {"0.0.0.0", 8},      {"10.0.0.0", 8},     {"100.64.0.0", 10},      {"127.0.0.0", 8},   {"169.254.0.0", 16},   {"172.16.0.0", 12},
    {"192.0.0.0", 24},   {"192.0.2.0", 24},   {"192.88.99.0", 24},     {"192.168.0.0", 16}, {"198.18.0.0", 15},    {"198.51.100.0", 24},
    {"203.0.113.0", 24}, {"224.0.0.0", 3},    {"::", 96},              {"::ffff:0:0", 96}, {"::ffff:0:0:0", 96},  {"64:ff9b::", 96},
    {"64:ff9b:1::", 48}, {"100::", 64},       {"100:0:0:1::", 64},     {"2001::", 32},     {"2001:2::", 48},      {"2001:10::", 28},
    {"2001:20::", 28},   {"2001:db8::", 32},  {"2002::", 16},          {"3fff::", 20},     {"5f00::", 16},        {"fc00::", 7},
    {"fe80::", 10},      {"fec0::", 10},      {"ff00::", 8},
};

static bool same_prefix(const uint8_t *a, const uint8_t *b, int bits) {
    int whole = bits / 8, rest = bits % 8;
    return memcmp(a, b, (size_t)whole) == 0 && (rest == 0 || (a[whole] ^ b[whole]) >> (8 - rest) == 0);
}

bool blood_curl_address_private(const uint8_t *address, size_t n) {
    if (n != 4 && n != 16) return true;
    for (size_t i = 0; i < sizeof not_public / sizeof *not_public; i++) {
        uint8_t net[16];
        if ((strchr(not_public[i].net, ':') ? 16 : 4) != n) continue;
        if (inet_pton(n == 16 ? AF_INET6 : AF_INET, not_public[i].net, net) != 1 || same_prefix(address, net, not_public[i].bits)) return true;
    }
    return false;
}

void blood_curl_transfer_public_only(bc_transfer *t, const uint8_t *proxy, size_t n, uint16_t port) {
    char text[INET6_ADDRSTRLEN] = "";
    t->public_only = true;
    if (n > 0 && memchr(proxy, 0, n)) {
        t->proxy_port = 0;
        t->proxy_len = 0;
        return;
    }
    if (n > 0 && n < sizeof text) memcpy(text, proxy, n);
    t->proxy_port = port;
    t->proxy_len = inet_pton(AF_INET, text, t->proxy) == 1 ? 4 : inet_pton(AF_INET6, text, t->proxy) == 1 ? 16 : 0;
}

const char *blood_curl_transfer_refused(const bc_transfer *t) { return t->refused; }

/* Whether the transfer may not connect to `to`. Notes the address if so. */
static bool refuses(bc_transfer *t, const struct curl_sockaddr *to) {
    if (!t->public_only) return false;
    const struct sockaddr *sa = &to->addr;
    const void *address = NULL;
    size_t n = 0;
    uint16_t port = 0;
    if (to->family == AF_INET && sa->sa_family == AF_INET && to->addrlen >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in = (const void *)sa;
        address = &in->sin_addr;
        port = ntohs(in->sin_port);
        n = 4;
    } else if (to->family == AF_INET6 && sa->sa_family == AF_INET6 && to->addrlen >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in = (const void *)sa;
        address = &in->sin6_addr;
        port = ntohs(in->sin6_port);
        n = 16;
    }
    if (!blood_curl_address_private(address, n)) return false;
    /* curl does not say which addresses it has found for a name, so every one with the port can be the proxy's then. */
    if (n > 0 && port > 0 && port == t->proxy_port && (t->proxy_len == 0 || (t->proxy_len == n && !memcmp(t->proxy, address, n)))) return false;
    if (!address || !inet_ntop(sa->sa_family, address, t->refused, sizeof t->refused)) strcpy(t->refused, "?");
    return true;
}

curl_socket_t bc_dial(void *user, curlsocktype purpose, struct curl_sockaddr *to) {
    bc_transfer *t = user;
    t->looking_up = false;
    /* Detaches `t` from any previous shared connection so watch.c cannot cut that one off while this attempt dials. */
    t->ends[0] = '\0';
    if (purpose != CURLSOCKTYPE_IPCXN || refuses(t, to) || !bc_transfer_may_go_out(t)) return CURL_SOCKET_BAD;
    /* Clears any refusal or allocation fault recorded on an earlier address of the same host. */
    t->fault = BC_FAULT_NONE;
    t->refused[0] = '\0';
    t->dialled = true;
    t->sent = false;
    /* A child process that inherited the socket would keep the connection open. */
#ifdef SOCK_CLOEXEC
    int fd = socket(to->family, to->socktype | SOCK_CLOEXEC, to->protocol);
#else
    bc_fork_lock();
    int fd = socket(to->family, to->socktype, to->protocol);
    if (fd >= 0) {
        int rc;
        do { rc = fcntl(fd, F_SETFD, FD_CLOEXEC); } while (rc < 0 && errno == EINTR);
        if (rc < 0) {
            close(fd);
            fd = CURL_SOCKET_BAD;
        }
    }
    bc_fork_unlock();
    if (fd == CURL_SOCKET_BAD) return CURL_SOCKET_BAD;
#endif
    if (fd < 0 || bc_socket_opened(t->home, fd, t)) return fd;
    t->fault = BC_FAULT_MEMORY;
    close(fd);
    return CURL_SOCKET_BAD;
}
