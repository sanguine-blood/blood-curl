/* Loaded into the test client. Whoever learns from a read that a connection has ended loses its processor for a while. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <sys/socket.h>
#include <unistd.h>

static ssize_t late(ssize_t n) {
    if (n == 0) usleep(400000);
    return n;
}

#ifdef __APPLE__

static ssize_t ours(int fd, void *bytes, size_t n, int flags) { return late(recv(fd, bytes, n, flags)); }

__attribute__((used, section("__DATA,__interpose"))) static struct {
    const void *ours, *theirs;
} replace = {(const void *)ours, (const void *)recv};

#else

ssize_t recv(int fd, void *bytes, size_t n, int flags) { return late(((ssize_t(*)(int, void *, size_t, int))dlsym(RTLD_NEXT, "recv"))(fd, bytes, n, flags)); }

/* OpenSSL uses it when curl leaves the socket to it, as older releases do. */
ssize_t read(int fd, void *bytes, size_t n) {
    int type;
    ssize_t got = ((ssize_t(*)(int, void *, size_t))dlsym(RTLD_NEXT, "read"))(fd, bytes, n);
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &(socklen_t){sizeof type}) ? got : late(got);
}

#endif
