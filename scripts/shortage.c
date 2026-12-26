/* Sends requests through the shim while something runs out, and once more when there is enough again. scripts/shortage-test.sh runs it with
     serve                  prints the port of a server for the others
     version                prints the number of the libcurl in use
     PORT memory N [all]    the N-th allocation fails, and with `all` every one after it
     PORT descriptors N     no descriptor from N up can be opened
     PORT watches N [all]   the system refuses to watch a socket the N-th time, or from then on
     PORT cloexec N [all]   setting FD_CLOEXEC fails the N-th time, or from then on (platforms without SOCK_CLOEXEC) */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#endif

/* How often there was a need for it, and when it is not met. */
typedef struct {
    atomic_long asked;
    long fail_at, fail_from; /* 0 for never */
} supply;
static supply memory, watches, cloexec;
static atomic_bool eintr_once;
static bool scarce(supply *s) {
    long nth = ++s->asked;
    return nth == s->fail_at || (s->fail_from > 0 && nth >= s->fail_from);
}
#ifndef SOCK_CLOEXEC
static int scarce_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    int arg = va_arg(ap, int);
    va_end(ap);
    if (cmd == F_SETFD) {
        if (atomic_exchange(&eintr_once, false)) {
            errno = EINTR;
            return -1;
        }
        if (scarce(&cloexec)) {
            errno = EBADF;
            return -1;
        }
    }
    return fcntl(fd, cmd, arg);
}
#endif
static void *scarce_malloc(size_t n) { return scarce(&memory) ? NULL : malloc(n); }
static void *scarce_calloc(size_t count, size_t n) { return scarce(&memory) ? NULL : calloc(count, n); }
static void *scarce_realloc(void *p, size_t n) { return scarce(&memory) ? NULL : realloc(p, n); }
static char *scarce_strdup(const char *s) { return scarce(&memory) ? NULL : strdup(s); }
static int refuse(void) {
    errno = ENOMEM;
    return -1;
}
#ifdef __APPLE__
static int scarce_kevent(int q, const struct kevent *change, int changes, struct kevent *out, int room, const struct timespec *wait) {
    bool adds = changes == 2 && (change[0].flags | change[1].flags) & EV_ADD;
    return adds && scarce(&watches) ? refuse() : kevent(q, change, changes, out, room, wait);
}
#define kevent(...) scarce_kevent(__VA_ARGS__)
#else
static int scarce_epoll_ctl(int q, int what, int fd, struct epoll_event *e) { return what == EPOLL_CTL_ADD && scarce(&watches) ? refuse() : epoll_ctl(q, what, fd, e); }
#define epoll_ctl scarce_epoll_ctl
#endif

/* curl gets its memory from the shim, so this covers both. */
#undef strdup
#define malloc scarce_malloc
#define calloc scarce_calloc
#define realloc scarce_realloc
#define strdup scarce_strdup
#ifndef SOCK_CLOEXEC
#define fcntl scarce_fcntl
#endif
#include "../c/dial.c"
#undef fcntl
#include "../c/engine.c"
#include "../c/memory.c"
#include "../c/transfer.c"
#include "../c/trust.c"
#include "../c/watch.c"

/* The head is too long for the buffer it starts in, and the body too long to be taken in one go. */
#define LONG_LINE 5000
#define BODY 40000

static int write_head(char *out, size_t room) { return snprintf(out, room, "HTTP/1.1 200 OK\r\nX-Long: %0*d\r\nContent-Length: %d\r\n\r\n", LONG_LINE, 0, BODY); }

static bool has(const char *in, size_t n, const char *words) { return memmem(in, n, words, strlen(words)); }

static void *answer(void *connection) {
    int fd = (int)(intptr_t)connection;
    static char body[BODY];
    char in[4096], head[LONG_LINE + 100];
    int n = write_head(head, sizeof head);
    size_t seen = 0;
    for (ssize_t got; (got = read(fd, in + seen, sizeof in - seen)) > 0;) {
        seen += (size_t)got;
        if (!has(in, seen, "the last word")) continue;
        bool whole = has(in, seen, "\r\nX-One: 1\r\n") && has(in, seen, "\r\nX-Two: 2\r\n");
        seen = 0;
        /* A client can fail for want of something, but not send a part of its request. */
        if (!whole) n = snprintf(head, sizeof head, "HTTP/1.1 400 Bad Request\r\nContent-Length: %d\r\n\r\n", BODY);
        if (write(fd, head, (size_t)n) < 0 || write(fd, body, sizeof body) < 0) break;
    }
    close(fd);
    return NULL;
}

/* Prints its port and answers requests until it is killed, or for ten minutes. */
static int serve(void) {
    struct sockaddr_in here = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof here;
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)&here, size) || listen(listener, 64) || getsockname(listener, (struct sockaddr *)&here, &size)) return 1;
    printf("%d\n", ntohs(here.sin_port));
    fflush(stdout);
    signal(SIGPIPE, SIG_IGN);
    alarm(600);
    for (;;) {
        int connection = accept(listener, NULL, NULL);
        pthread_t thread;
        if (connection < 0 || pthread_create(&thread, NULL, answer, (void *)(intptr_t)connection)) return 1;
        pthread_detach(thread);
    }
}

static CURLcode set_text(bc_transfer *t, const char *name, const char *text) { return blood_curl_transfer_set_text(t, name, (const uint8_t *)text, strlen(text)); }
static CURLcode add_header(bc_transfer *t, const char *line) { return blood_curl_transfer_add_header(t, (const uint8_t *)line, strlen(line)); }
static CURLcode set_upload(bc_transfer *t, const char *body) { return blood_curl_transfer_set_upload(t, (const uint8_t *)body, strlen(body)); }

static void broken(const char *what, long got, long want) {
    fprintf(stderr, "%s: %ld instead of %ld\n", what, got, want);
    exit(1);
}

/* A POST that makes the shim allocate wherever it can. NULL if it did not get under way. */
static bc_transfer *post(bc_engine *e, const char *url) {
    bc_transfer *t = blood_curl_transfer_new(4000, 20000);
    if (!t) return NULL;
    if (!set_text(t, "URL", url) && !set_text(t, "NOPROXY", "") && !set_text(t, "PROXY", url) && !set_text(t, "CAINFO", "/dev/null") && !blood_curl_transfer_unset(t, "CAPATH") &&
        !blood_curl_transfer_shun_system(t) && !add_header(t, "X-One: 1") && !add_header(t, "X-Two: 2") && !set_upload(t, "replaced") && !set_upload(t, "the last word") &&
        !blood_curl_transfer_start(t, e)) return t;
    blood_curl_transfer_free(t);
    return NULL;
}

/* A flood on a connection that the shim does not know of would never end. */
static void expect_known(const bc_transfer *t) {
    for (size_t i = 0; i < t->home->socket_count; i++)
        if (t->home->sockets[i].up && !strcmp(t->home->sockets[i].ends, t->ends)) return;
    broken("connections that the shim knows of", 0, 1);
}

/* Takes in what there is of an answer, or `bits` of it, and frees a transfer that is done, as batch.blood does. Whether there is more to take. It is a failure of the test if a part of an answer is taken for all of it. */
static bool take(bc_transfer **at, size_t *body, int *whole, bool bits) {
    bc_transfer *t = *at;
    bc_progress p;
    uint8_t bytes[LONG_LINE + 100];
    blood_curl_transfer_look(t, &p);
    if (p.sent && !p.done) expect_known(t);
    if (p.head) {
        long got = (long)blood_curl_transfer_take_head(t, bytes, sizeof bytes), want = write_head(NULL, 0);
        if (p.head_len > 0 && got != want) broken("bytes of the head", got, want);
    }
    do {
        *body += blood_curl_transfer_read(t, bytes, sizeof bytes);
        blood_curl_transfer_look(t, &p);
    } while (p.waiting > 0 && !bits);
    if (p.waiting > 0 || !p.done) return p.waiting > 0;
    if (p.code || p.fault) printf("%s\n", blood_curl_transfer_error(t));
    else if (*body != BODY) broken("bytes of the body", (long)*body, BODY);
    else ++*whole;
    blood_curl_transfer_free(t);
    *at = NULL;
    return false;
}

/* Whether `n` requests at a time, on up to `most` connections, all bring their answers. */
static bool post_all(bc_engine *e, const char *url, int n, uint32_t most) {
    bc_transfer *t[2] = {NULL, NULL};
    size_t body[2] = {0, 0};
    int whole = 0;
    bool sound = !blood_curl_engine_host_limit(e, most);
    for (int i = 0; i < n; i++) t[i] = post(e, url);
    /* A curl that has lost its timer for want of memory may wait forever. The limits that end this are not in the shim. */
    for (int idle = 0; sound && idle < 10;) {
        sound = !blood_curl_engine_turn(e);
        /* Read in bits, a transfer is paused several times. */
        bool more = false;
        for (int i = 0; i < n; i++)
            if (t[i]) more = take(&t[i], &body[i], &whole, n == 1) || more;
        if (more) continue;
        if (!t[0] && !t[1]) break;
        uint64_t due = blood_curl_engine_due(e) / 1000000;
        if (poll(&(struct pollfd){.fd = blood_curl_engine_queue(e), .events = POLLIN}, 1, due < 200 ? (int)due + 1 : 200) == 0 && due >= 200) idle++;
    }
    for (int i = 0; i < n; i++)
        if (t[i]) blood_curl_transfer_free(t[i]);
    return whole == n;
}

/* How many descriptors are open. A child process must not get any that were not already open at the start, but for the local sockets or the pipe that curl_multi_init opens for itself. `queue` looks like a pipe on macOS, and is no exception. */
static int descriptors(const bool inherited[256], int queue) {
    int n = 0;
    for (int fd = 0; fd < 256; fd++) {
        int flags = fcntl(fd, F_GETFD);
        if (flags < 0) continue;
        n++;
        if (inherited[fd]) continue;
        struct stat kind;
        struct sockaddr_storage name = {0};
        socklen_t size = sizeof name;
        bool local = fd != queue && fstat(fd, &kind) == 0 && (S_ISFIFO(kind.st_mode) || (S_ISSOCK(kind.st_mode) && getsockname(fd, (struct sockaddr *)&name, &size) == 0 && name.ss_family == AF_UNIX));
        if (!local && !(flags & FD_CLOEXEC)) broken("a descriptor that a child process gets", fd, -1);
    }
    return n;
}

/* The second request finds the connection of the first, which the next two have to share. The last two have one each. */
static bool requests(const char *url, const bool inherited[256]) {
    bc_engine *e = blood_curl_engine_new();
    if (!e) return false;
    if (blood_curl_engine_queue(e) < 0) broken("the descriptor to wait on", blood_curl_engine_queue(e), 3);
    bool all = post_all(e, url, 1, 1);
    all = post_all(e, url, 1, 1) && all;
    all = post_all(e, url, 2, 1) && all;
    all = post_all(e, url, 2, 2) && all;
    descriptors(inherited, blood_curl_engine_queue(e));
    blood_curl_engine_free(e);
    return all;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "serve") == 0) return serve();
    if (argc == 2 && strcmp(argv[1], "version") == 0) return printf("%u\n", curl_version_info(CURLVERSION_NOW)->version_num) < 0;
    if (argc < 4) return 2;
    supply *short_of = strcmp(argv[2], "memory") == 0 ? &memory : strcmp(argv[2], "watches") == 0 ? &watches : strcmp(argv[2], "cloexec") == 0 ? &cloexec : NULL;
    long n = atol(argv[3]);
    alarm(60);
    char url[64];
    snprintf(url, sizeof url, "http://127.0.0.1:%s/", argv[1]);

    struct rlimit usual, few;
    getrlimit(RLIMIT_NOFILE, &usual);
    few = usual;
    if (!short_of) few.rlim_cur = (rlim_t)n;
    bool worked = false, inherited[256] = {0};
    long needed = 0;
    int before = 0;
    for (int fd = 0; fd < 256; fd++) inherited[fd] = fcntl(fd, F_GETFD) >= 0;
    /* The second time, curl is running already. */
    for (int round = 0; round < 2; round++) {
        memory.asked = watches.asked = cloexec.asked = 0;
        eintr_once = short_of == &cloexec && n == 0;
        setrlimit(RLIMIT_NOFILE, &few);
        if (short_of && argc > 4) short_of->fail_from = n;
        else if (short_of) short_of->fail_at = n;
        worked = requests(url, inherited);
        if (round == 0) needed = short_of ? short_of->asked : 0;

        memory.fail_at = memory.fail_from = watches.fail_at = watches.fail_from = cloexec.fail_at = cloexec.fail_from = 0;
        eintr_once = false;
        setrlimit(RLIMIT_NOFILE, &usual);
        /* What a library opens for good, it has opened in the first round. A thread that curl started for a lookup can take a moment to close its own. */
        for (int wait = 0; round > 0 && descriptors(inherited, -1) > before; wait++) {
            if (wait == 200) broken("descriptors after a shortage", descriptors(inherited, -1), before);
            usleep(10000);
        }
        memory.asked = 0;
        if (!requests(url, inherited)) broken("requests that work when there is enough again", 0, 1);
        if (memory.asked < 50) broken("allocations that curl made through the shim, which would wipe them", memory.asked, 50);
        before = descriptors(inherited, -1);
    }
    printf("%s %ld\n", worked ? "worked" : "failed", needed);
    return 0;
}
