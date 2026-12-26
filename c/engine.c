#include "shim.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/epoll.h>
#endif

/* How long a turn goes on to the next socket, since the limits are waiting. */
#define TURN_NS INT64_C(100000000)

int64_t bc_clock_ns(clockid_t id) {
    struct timespec t = {0};
    clock_gettime(id, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int64_t now_ns(void) { return bc_clock_ns(CLOCK_MONOTONIC); }

uint64_t blood_curl_uptime_ns(void) {
#ifdef __APPLE__
    return (uint64_t)bc_clock_ns(CLOCK_MONOTONIC_RAW);
#else
    return (uint64_t)bc_clock_ns(CLOCK_BOOTTIME);
#endif
}

typedef struct {
    curl_socket_t fd;
    int events; /* CURL_CSELECT_* */
} activity;

#ifdef __APPLE__

/* No child process gets a kqueue. */
static int queue_open(void) { return kqueue(); }

static bool queue_watch(int q, curl_socket_t fd, bool in, bool out) {
    struct kevent change[2], result[2];
    EV_SET(&change[0], fd, EVFILT_READ, (in ? EV_ADD : EV_DELETE) | EV_RECEIPT, 0, 0, NULL);
    EV_SET(&change[1], fd, EVFILT_WRITE, (out ? EV_ADD : EV_DELETE) | EV_RECEIPT, 0, 0, NULL);
    int n;
    do n = kevent(q, change, 2, result, 2, NULL);
    while (n < 0 && errno == EINTR);
    /* Deleting what was never added fails, and is fine. */
    return n == 2 && !(in && result[0].data) && !(out && result[1].data);
}

/* The next socket that is ready. The number of those, or -1 if the queue is not one any more. */
static int queue_take(int q, activity *out) {
    struct kevent event;
    int n = kevent(q, NULL, 0, &event, 1, &(struct timespec){0});
    if (n == 1) *out = (activity){.fd = (curl_socket_t)event.ident, .events = event.filter == EVFILT_READ ? CURL_CSELECT_IN : CURL_CSELECT_OUT};
    return n;
}

/* curl switches SIGPIPE off on each of its sockets here, with SO_NOSIGPIPE. */
static void pipe_guard_enter(bc_call *c) { (void)c; }
static void pipe_guard_leave(bc_call *c) { (void)c; }

#else

static int queue_open(void) { return epoll_create1(EPOLL_CLOEXEC); }

static bool queue_watch(int q, curl_socket_t fd, bool in, bool out) {
    struct epoll_event e = {.events = (in ? EPOLLIN : 0u) | (out ? EPOLLOUT : 0u), .data.fd = fd};
    if (!in && !out) return epoll_ctl(q, EPOLL_CTL_DEL, fd, &e) == 0 || errno == ENOENT || errno == EBADF;
    return epoll_ctl(q, EPOLL_CTL_MOD, fd, &e) == 0 || (errno == ENOENT && epoll_ctl(q, EPOLL_CTL_ADD, fd, &e) == 0);
}

static int queue_take(int q, activity *out) {
    struct epoll_event event;
    int n = epoll_wait(q, &event, 1, 0);
    if (n == 1) {
        uint32_t seen = event.events;
        /* Given only an error, curl reports "select/poll returned error". Told to read and write, it finds the real one. */
        if (seen & (EPOLLERR | EPOLLHUP)) seen |= EPOLLIN | EPOLLOUT;
        *out = (activity){.fd = event.data.fd, .events = (seen & EPOLLIN ? CURL_CSELECT_IN : 0) | (seen & EPOLLOUT ? CURL_CSELECT_OUT : 0)};
    }
    return n;
}

/* Linux sends SIGPIPE to the thread that wrote. curl masks its own socket writes, but older releases let OpenSSL write for itself. */
static void pipe_guard_enter(bc_call *c) {
    sigset_t broken, pending;
    sigemptyset(&broken);
    sigaddset(&broken, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &broken, &c->old);
    sigpending(&pending);
    c->pending = sigismember(&pending, SIGPIPE);
}

static void pipe_guard_leave(bc_call *c) {
    if (!c->pending) {
        sigset_t broken;
        sigemptyset(&broken);
        sigaddset(&broken, SIGPIPE);
        while (sigtimedwait(&broken, NULL, &(struct timespec){0}) < 0 && errno == EINTR) {}
    }
    pthread_sigmask(SIG_SETMASK, &c->old, NULL);
}

#endif

void bc_call_enter(bc_call *c, bc_engine *e) {
    c->engine = e;
    pipe_guard_enter(c);
    if (e) bc_watch_enter(e);
}

void bc_call_leave(bc_call *c) {
    if (c->engine) bc_watch_leave(c->engine);
    pipe_guard_leave(c);
}

static pthread_once_t named = PTHREAD_ONCE_INIT;
static char version[256];
static uint32_t version_number;

static void pick_and_name(void) {
    /* Apple's libcurl otherwise lets the CURL_SSL_BACKEND variable pick SecureTransport, which stops at TLS 1.2. A libcurl without OpenSSL or a fork of it refuses this and keeps what it has. */
    curl_global_sslset(CURLSSLBACKEND_OPENSSL, NULL, NULL);
    /* Both write to static memory on every call, so they are asked once. */
    strncpy(version, curl_version(), sizeof version - 1);
    version_number = curl_version_info(CURLVERSION_NOW)->version_num;
}

const char *blood_curl_version(void) {
    pthread_once(&named, pick_and_name);
    return version;
}

uint32_t blood_curl_version_number(void) {
    pthread_once(&named, pick_and_name);
    return version_number;
}

/* Whether curl is ready for use. If it is not, nobody may go on, since curl would then start by itself, with an allocator that does not wipe. A failure is not remembered: memory or descriptors can be back by the next call. */
bool bc_start_curl(void) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static bool ready;
    pthread_once(&named, pick_and_name);
    pthread_mutex_lock(&lock);
    if (!ready) {
        /* LibreSSL reads a configuration file here, and ends the process if there is no descriptor left to open it with. */
        int spare = queue_open();
        if (spare >= 0) {
            close(spare);
            ready = bc_wiping_init() == CURLE_OK;
        }
    }
    bool now = ready;
    pthread_mutex_unlock(&lock);
    return now;
}

static int on_socket(CURL *easy, curl_socket_t fd, int what, void *user, void *assigned) {
    (void)easy;
    (void)assigned;
    bc_engine *e = user;
    bool in = what == CURL_POLL_IN || what == CURL_POLL_INOUT;
    bool out = what == CURL_POLL_OUT || what == CURL_POLL_INOUT;
    /* Told of a failure in curl_easy_pause, curl takes the whole engine for dead and says so to nobody. */
    if (!queue_watch(e->queue, fd, in, out)) e->broken = true;
    return 0;
}

static int on_timer(CURLM *multi, long ms, void *user) {
    (void)multi;
    bc_engine *e = user;
    int64_t now = now_ns();
    e->due_ns = ms < 0 ? -1 : ms > (INT64_MAX - now) / 1000000 ? INT64_MAX : now + (int64_t)ms * 1000000;
    return 0;
}

bc_engine *blood_curl_engine_new(void) {
    if (!bc_start_curl()) return NULL;
    bc_engine *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    bc_watch_add(e);
    e->due_ns = -1;
    e->queue = queue_open();
    e->multi = curl_multi_init();
    if (e->queue < 0 || !e->multi || curl_multi_setopt(e->multi, CURLMOPT_SOCKETFUNCTION, on_socket) ||
        curl_multi_setopt(e->multi, CURLMOPT_SOCKETDATA, e) || curl_multi_setopt(e->multi, CURLMOPT_TIMERFUNCTION, on_timer) ||
        curl_multi_setopt(e->multi, CURLMOPT_TIMERDATA, e)) {
        blood_curl_engine_free(e);
        return NULL;
    }
    return e;
}

static void *engine_end(void *user) {
    bc_engine *e = user;
    while (e->left) {
        bc_transfer *t = e->left;
        e->left = t->next;
        bc_transfer_end(t);
    }
    bc_call c;
    bc_call_enter(&c, e);
    /* Closing its connections makes curl call on_socket, so the queue has to outlive the multi handle. */
    if (e->multi) curl_multi_cleanup(e->multi);
    bc_call_leave(&c);
    bc_watch_remove(e);
    if (e->queue >= 0) close(e->queue);
    free(e->sockets);
    free(e);
    return NULL;
}

void blood_curl_engine_free(bc_engine *e) {
    pthread_t thread;
    /* Somebody has to wait for the lookups. */
    if (!e->left || !bc_thread_start(&thread, engine_end, e)) engine_end(e);
}

CURLMcode blood_curl_engine_host_limit(bc_engine *e, uint32_t n) { return curl_multi_setopt(e->multi, CURLMOPT_MAX_HOST_CONNECTIONS, (long)n); }

int blood_curl_engine_queue(const bc_engine *e) { return e->queue; }

static void collect_finished(bc_engine *e) {
    int left;
    CURLMsg *m;
    while ((m = curl_multi_info_read(e->multi, &left))) {
        char *user = NULL;
        if (m->msg != CURLMSG_DONE || curl_easy_getinfo(m->easy_handle, CURLINFO_PRIVATE, &user) || !user) continue;
        bc_transfer_finish((bc_transfer *)(void *)user, m->data.result);
    }
}

/* Has curl look at one socket, in a call of its own for the thread in watch.c. Only one that does not end is a problem. */
static CURLMcode socket_action(bc_engine *e, curl_socket_t fd, int events) {
    int running;
    bc_watch_enter(e);
    return curl_multi_socket_action(e->multi, fd, events, &running);
}

CURLMcode blood_curl_engine_turn(bc_engine *e) {
    if (e->broken) return CURLM_INTERNAL_ERROR;
    bc_call c;
    bc_call_enter(&c, e);
    CURLMcode rc = CURLM_OK;
    if (e->due_ns >= 0 && e->due_ns <= now_ns()) {
        e->due_ns = -1;
        rc = socket_action(e, CURL_SOCKET_TIMEOUT, 0);
    }
    /* Asked on every turn, since a kqueue without events left still reads as ready to whoever waits on it until it has said so. The turn ends when the first sockets come round again, since a fast server would otherwise put off the limits. */
    activity mark = {0}, next;
    int64_t from = now_ns(), end = from + TURN_NS;
    for (unsigned i = 0; rc == CURLM_OK && !e->broken && (i == 0 || from < end); i++) {
        /* Asking for one at a time puts it behind the others. If they came many at a time and the end of a turn left some over, those would be the last again in the next turn, and never be served while the first are busy. */
        int n = queue_take(e->queue, &next);
        if (n < 0 && errno != EINTR) e->broken = true;
        if (n < 1 || (i > 0 && next.fd == mark.fd && next.events == mark.events)) break;
        /* Moves on with every power of two, since a socket that has fallen silent does not come round again. */
        if ((i & (i - 1)) == 0) mark = next;
        rc = socket_action(e, next.fd, next.events);
        int64_t to = now_ns();
        /* The others may have had their answers all the while. */
        if (to - from > 10 * TURN_NS) end = to + TURN_NS;
        from = to;
    }
    /* libcurl 8.18 has OpenSSL read ahead. A request that is sent back can leave the answer to another inside, and no socket would tell of that. */
    for (unsigned pass = 0; rc == CURLM_OK && !e->broken && e->refused && (pass == 0 || from < end); pass++) {
        e->refused = false;
        for (size_t i = e->socket_count; rc == CURLM_OK && !e->broken && i-- > 0;)
            if (i < e->socket_count && e->sockets[i].fd >= 0) rc = socket_action(e, e->sockets[i].fd, CURL_CSELECT_IN);
        from = now_ns();
    }
    collect_finished(e);
    bc_call_leave(&c);
    if (rc) e->broken = true;
    return e->broken && !rc ? CURLM_INTERNAL_ERROR : rc;
}

bool blood_curl_engine_sound(const bc_engine *e) { return !e->broken; }

uint64_t blood_curl_engine_due(const bc_engine *e) {
    if (e->broken || e->refused) return 0;
    if (e->due_ns < 0) return UINT64_MAX;
    int64_t left = e->due_ns - now_ns();
    return left > 0 ? (uint64_t)left : 0;
}

const char *blood_curl_engine_error(CURLMcode code) { return curl_multi_strerror(code); }

bool bc_engine_hung_up(const bc_engine *e, const bc_ends ends) {
#ifdef POLLRDHUP
    const short gone = POLLRDHUP | POLLHUP | POLLERR;
#else
    const short gone = POLLHUP | POLLERR; /* macOS has no name of its own for a peer that has only stopped sending. */
#endif
    for (size_t i = 0; i < e->socket_count; i++) {
        struct pollfd p = {.fd = e->sockets[i].fd, .events = (short)(POLLIN | gone)};
        if (!strcmp(e->sockets[i].ends, ends) && poll(&p, 1, 0) > 0 && p.revents & gone) return true;
    }
    return false;
}
