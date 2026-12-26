/* Loaded into the test client. A large write of TLS gets stuck in the middle, and the thread then loses its processor until something comes from the other end. If that is the end of the connection, a part of the request was sent and curl never hears of it. The first large write without TLS gets stuck before its first byte instead, which is the one case in which nothing was sent. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/socket.h>

enum { LARGE = 12000, ROOM = 5000 };

typedef ssize_t send_bytes(int fd, const void *bytes, size_t n, int flags);

static void wait_for_word(int fd, int ms) { poll(&(struct pollfd){.fd = fd, .events = POLLIN}, 1, ms); }

static ssize_t send_narrow(send_bytes *real, int fd, const void *bytes, size_t n, int flags) {
    static int full = -1;
    static bool plain_before;
    if (fd == full) {
        full = -1;
        /* On a connection that stays, nothing comes. */
        wait_for_word(fd, 300);
        errno = EAGAIN;
        return -1;
    }
    if (n < LARGE) return real(fd, bytes, n, flags);
    /* The type of a TLS record with data. */
    if (*(const char *)bytes == 23) {
        full = fd;
        return real(fd, bytes, ROOM, flags);
    }
    if (!plain_before) wait_for_word(fd, 10000);
    plain_before = true;
    return real(fd, bytes, n, flags);
}

#ifdef __APPLE__

static ssize_t ours(int fd, const void *bytes, size_t n, int flags) { return send_narrow(send, fd, bytes, n, flags); }

__attribute__((used, section("__DATA,__interpose"))) static struct {
    const void *ours, *theirs;
} replace = {(const void *)ours, (const void *)send};

#else

ssize_t send(int fd, const void *bytes, size_t n, int flags) { return send_narrow((send_bytes *)dlsym(RTLD_NEXT, "send"), fd, bytes, n, flags); }

static ssize_t their_write(int fd, const void *bytes, size_t n, int flags) {
    (void)flags;
    return ((ssize_t(*)(int, const void *, size_t))dlsym(RTLD_NEXT, "write"))(fd, bytes, n);
}

/* OpenSSL uses it when curl leaves the socket to it, as older releases do. */
ssize_t write(int fd, const void *bytes, size_t n) {
    int type;
    bool socket = !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &(socklen_t){sizeof type});
    return socket ? send_narrow(their_write, fd, bytes, n, 0) : their_write(fd, bytes, n, 0);
}

#endif
