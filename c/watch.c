/* While bytes keep coming, curl goes on with the refusal of a proxy or the frames of HTTP/2, and a TLS library with a handshake, without a look at the time. A server that sends faster than they read keeps the call for itself, and with it every other transfer of the engine. So one thread for the whole process looks at the calls that take long, and shuts down the connection that is to blame. Most of what TLS can be flooded with is counted in transfer.c instead. */
#include "shim.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

#define TICK_NS 25000000
/* What a connection may send before it can carry a request, however long that takes. Certificates fit in easily, and so does the head of a proxy's answer, which curl reads byte by byte and ends after 300 KB. */
#define SETUP_MAX (512 * 1024)
/* How long a call may keep a processor busy if less than one byte in so many that it reads is handed on. A one-byte HTTP/2 DATA frame with maximum padding (255 bytes) in a TLS 1.3 record of its own takes 288 wire bytes. */
#define SILENT_NS INT64_C(2000000000)
#define SILENT_SHARE 512
/* Releases 8.1 to 8.6 read a connection with HTTP/2 until they have all of the answer that they are after, or 10 MB of it, and keep as much of each other one meanwhile. For a hundred of these a fast processor can need almost two seconds, and a slow one ten times as long. */
#define SILENT_HOARD_NS INT64_C(20000000000)

/* For what follows and for the parts of an engine that shim.h says so about. Whoever holds it takes no other lock and calls nothing of curl's. */
struct cond_slot {
    pthread_cond_t cond;
    struct cond_slot *old;
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct cond_slot *wake, *old_wakes;
static bc_engine *engines;
static pthread_t thread;
static bool running, asleep;

/* How much curl has read from a socket: what has come, less what still waits. Behind a lost packet macOS counts data as come that nobody can read yet. 0 if the system does not tell, as in gVisor. */
static uint64_t bytes_read(curl_socket_t fd) {
    uint64_t came = 0;
    int waiting = 0;
#ifdef __APPLE__
    struct tcp_connection_info info = {0};
    socklen_t size = sizeof info;
    if (getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &size) == 0) came = info.tcpi_rxbytes;
#else
    /* The last one is tcpi_bytes_received, which not every C library has in its headers. */
    uint64_t info[17] = {0};
    socklen_t size = sizeof info;
    if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, info, &size) == 0) came = info[16];
#endif
    /* Asked second, so that what arrives in between makes the result smaller. */
    if (ioctl(fd, FIONREAD, &waiting)) return 0;
    return came > (uint64_t)waiting ? came - (uint64_t)waiting : 0;
}

/* How long `thread` has had a processor, or 0 if the system does not tell. Time that passes while it waits for one says nothing about what curl is doing. */
static int64_t cpu_ns(pthread_t thread) {
#ifdef __APPLE__
    thread_basic_info_data_t info;
    mach_msg_type_number_t size = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(thread), THREAD_BASIC_INFO, (thread_info_t)&info, &size)) return 0;
    return (info.user_time.seconds + info.system_time.seconds) * INT64_C(1000000000) + (info.user_time.microseconds + info.system_time.microseconds) * INT64_C(1000);
#else
    clockid_t clock;
    return pthread_getcpuclockid(thread, &clock) ? 0 : bc_clock_ns(clock);
#endif
}

/* Whether `t` is on that connection, or is making it. */
static bool carries(const bc_socket *s, const bc_transfer *t) { return s->up ? !strcmp(s->ends, t->ends) : s->opener == t; }

/* Unlike a close, this can be done from another thread. curl finds the connection ended. */
static void drain_shutdown(curl_socket_t fd) {
    static char rest[65536];
    shutdown(fd, SHUT_RDWR);
    /* On Linux curl would still get everything that has come before, which can be 6 MB. */
    size_t dirtied = 0;
    for (ssize_t r; (r = recv(fd, rest, sizeof rest, MSG_DONTWAIT)) > 0 || (r < 0 && errno == EINTR);)
        if (r > 0 && (size_t)r > dirtied) dirtied = (size_t)r;
    bc_wipe(rest, dirtied);
}

static void cut_off(bc_socket *s) {
    s->cut = true;
    drain_shutdown(s->fd);
}

/* Cuts off what keeps `e` busy. Whether it is in a call at all. */
static bool look(bc_engine *e) {
    if (e->calls % 2 == 0) return false;
    uint64_t heard = e->heard, most = 0;
    int64_t cpu = cpu_ns(e->caller);
    uint32_t version = blood_curl_version_number();
    int64_t enough = version >= 0x080100 && version < 0x080700 ? SILENT_HOARD_NS : SILENT_NS;
    bool begins = e->seen_call != e->calls, due = !begins && cpu - e->seen_cpu > enough;
    bc_socket *loudest = NULL;
    for (size_t i = 0; i < e->socket_count; i++) {
        bc_socket *s = &e->sockets[i];
        if (s->cut) continue;
        uint64_t read = bytes_read(s->fd);
        if (!s->up && read > SETUP_MAX) {
            cut_off(s);
            continue;
        }
        if (read > s->read + most) {
            most = read - s->read;
            loudest = s;
        }
        if (begins || due) s->read = read;
    }
    if (due && most > SETUP_MAX && heard - e->seen_heard < most / SILENT_SHARE) cut_off(loudest);
    if (begins || due) {
        e->seen_call = e->calls;
        e->seen_heard = heard;
        e->seen_cpu = cpu;
    }
    return true;
}

/* Waits for `wake`, but not for long. */
static void tick(void) {
#ifdef __APPLE__
    pthread_cond_timedwait_relative_np(&wake->cond, &lock, &(struct timespec){.tv_nsec = TICK_NS});
#else
    struct timespec end = {0};
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_nsec += TICK_NS;
    if (end.tv_nsec >= 1000000000) {
        end.tv_nsec -= 1000000000;
        end.tv_sec++;
    }
    pthread_cond_timedwait(&wake->cond, &lock, &end);
#endif
}

static void *watch(void *unused) {
    (void)unused;
    pthread_mutex_lock(&lock);
    for (;;) {
        bool busy = false;
        for (bc_engine *e = engines; e; e = e->next) busy = look(e) || busy;
        /* Whoever makes the next call wakes it, which is no more than once in a tick. */
        asleep = !busy;
        while (asleep) pthread_cond_wait(&wake->cond, &lock);
        tick();
    }
}

static void before_fork(void) { pthread_mutex_lock(&lock); }

static void after_fork(void) { pthread_mutex_unlock(&lock); }

/* Only the thread that forked goes on in the child, and that one was not in a call. Its next transfer starts a thread again with a fresh condition variable, since the parent's may have had a waiter. A child that comes about while another thread is starting curl cannot use it. A fork that waited for the end of that would hang on macOS, whose curl registers handlers of its own then. */
static void after_fork_in_child(void) {
    running = asleep = false;
    if (wake) {
        wake->old = old_wakes;
        old_wakes = wake;
        wake = NULL;
    }
    for (bc_engine *e = engines; e; e = e->next) e->calls += e->calls % 2;
    after_fork();
}

/* Before anybody can hold the lock. */
__attribute__((constructor)) static void mind_forks(void) { pthread_atfork(before_fork, after_fork, after_fork_in_child); }

void bc_fork_lock(void) { pthread_mutex_lock(&lock); }

void bc_fork_unlock(void) { pthread_mutex_unlock(&lock); }

bool bc_thread_start(pthread_t *out, void *(*run)(void *), void *user) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    int rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (rc == 0) {
        sigset_t all, old;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &old);
        rc = pthread_create(out, &attr, run, user);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    }
    pthread_attr_destroy(&attr);
    return rc == 0;
}

bool bc_watch_start(void) {
    pthread_mutex_lock(&lock);
    if (!running) {
        struct cond_slot *slot = calloc(1, sizeof *slot);
        if (slot) {
            pthread_condattr_t how;
            if (pthread_condattr_init(&how) == 0) {
                int clock_rc = 0;
#ifndef __APPLE__
                clock_rc = pthread_condattr_setclock(&how, CLOCK_MONOTONIC);
#endif
                if (clock_rc == 0 && pthread_cond_init(&slot->cond, &how) == 0) {
                    wake = slot;
                    running = bc_thread_start(&thread, watch, NULL);
                    if (!running) {
                        pthread_cond_destroy(&slot->cond);
                        wake = NULL;
                        free(slot);
                    }
                } else {
                    free(slot);
                }
                pthread_condattr_destroy(&how);
            } else {
                free(slot);
            }
        }
    }
    bool now = running;
    pthread_mutex_unlock(&lock);
    return now;
}

void bc_watch_add(bc_engine *e) {
    pthread_mutex_lock(&lock);
    e->next = engines;
    engines = e;
    pthread_mutex_unlock(&lock);
}

void bc_watch_remove(bc_engine *e) {
    pthread_mutex_lock(&lock);
    bc_engine **at = &engines;
    while (*at != e) at = &(*at)->next;
    *at = e->next;
    pthread_mutex_unlock(&lock);
}

void bc_watch_enter(bc_engine *e) {
    pthread_mutex_lock(&lock);
    e->calls = (e->calls + 1) | 1;
    e->caller = pthread_self();
    bool sleeper = asleep;
    pthread_cond_t *cond = wake ? &wake->cond : NULL;
    asleep = false;
    pthread_mutex_unlock(&lock);
    if (sleeper && cond) pthread_cond_signal(cond);
}

void bc_watch_leave(bc_engine *e) {
    pthread_mutex_lock(&lock);
    e->calls++;
    pthread_mutex_unlock(&lock);
}

bool bc_socket_opened(bc_engine *e, curl_socket_t fd, bc_transfer *opener) {
    pthread_mutex_lock(&lock);
    bool room = e->socket_count < e->socket_room;
    if (!room) {
        size_t n = e->socket_room > 0 ? 2 * e->socket_room : 1;
        bc_socket *more = realloc(e->sockets, n * sizeof *more);
        if (more) {
            e->sockets = more;
            e->socket_room = n;
            room = true;
        }
    }
    if (room) e->sockets[e->socket_count++] = (bc_socket){.fd = fd, .opener = opener};
    pthread_mutex_unlock(&lock);
    return room;
}

static bool addr_matches(const struct sockaddr *sa, const char *ip, int port) {
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *in = (const void *)sa;
        struct in_addr want;
        return ntohs(in->sin_port) == port && inet_pton(AF_INET, ip, &want) == 1 && memcmp(&in->sin_addr, &want, sizeof want) == 0;
    }
    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *in = (const void *)sa;
        struct in6_addr want;
        return ntohs(in->sin6_port) == port && inet_pton(AF_INET6, ip, &want) == 1 && memcmp(&in->sin6_addr, &want, sizeof want) == 0;
    }
    return false;
}

void bc_socket_up(bc_engine *e, const bc_transfer *t, const char *local_ip, int local_port, const char *remote_ip, int remote_port) {
    pthread_mutex_lock(&lock);
    for (size_t i = e->socket_count; i-- > 0;) {
        bc_socket *s = &e->sockets[i];
        /* An earlier connection with the same ends that was cut off. */
        if (s->up && s->fd < 0 && carries(s, t)) {
            *s = e->sockets[--e->socket_count];
            continue;
        }
        if (s->up) continue;
        /* If the transfer that opened the connection has been given up, both ends tell whether it is this one. While that is there, `opener` names it directly. */
        if (s->opener) {
            if (s->opener != t) continue;
        } else {
            if (s->fd < 0) continue;
            struct sockaddr_storage here = {0}, there = {0};
            socklen_t hl = sizeof here, tl = sizeof there;
            if (getsockname(s->fd, (struct sockaddr *)&here, &hl) != 0 || getpeername(s->fd, (struct sockaddr *)&there, &tl) != 0 ||
                !addr_matches((struct sockaddr *)&here, local_ip, local_port) || !addr_matches((struct sockaddr *)&there, remote_ip, remote_port))
                continue;
        }
        s->opener = NULL;
        /* What was cut off when the transfer tried another address does not matter any more. */
        if (s->fd < 0) {
            *s = e->sockets[--e->socket_count];
            continue;
        }
        s->up = true;
        memcpy(s->ends, t->ends, sizeof s->ends);
    }
    pthread_mutex_unlock(&lock);
}

void bc_socket_forget(bc_engine *e, const bc_transfer *t) {
    pthread_mutex_lock(&lock);
    for (size_t i = e->socket_count; i-- > 0;) {
        bc_socket *s = &e->sockets[i];
        if (s->opener != t) continue;
        if (s->fd < 0) *s = e->sockets[--e->socket_count];
        else s->opener = NULL;
    }
    pthread_mutex_unlock(&lock);
}

int bc_socket_close(void *user, curl_socket_t fd) {
    bc_engine *e = user;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < e->socket_count; i++) {
        bc_socket *s = &e->sockets[i];
        if (s->fd != fd) continue;
        /* One that was cut off stays while a transfer can still ask about it. */
        if (s->cut && (s->up || s->opener)) s->fd = -1;
        else *s = e->sockets[--e->socket_count];
        break;
    }
    pthread_mutex_unlock(&lock);
    /* Only now can its number stand for something else. */
    return close(fd);
}

void bc_socket_cut(bc_engine *e, const bc_transfer *t) {
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < e->socket_count; i++)
        if (!e->sockets[i].cut && carries(&e->sockets[i], t)) cut_off(&e->sockets[i]);
    pthread_mutex_unlock(&lock);
}

void bc_socket_drop(bc_engine *e, const bc_transfer *t) {
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < e->socket_count; i++) {
        bc_socket *s = &e->sockets[i];
        if (s->up && s->fd >= 0 && carries(s, t)) drain_shutdown(s->fd);
    }
    pthread_mutex_unlock(&lock);
}

bool bc_socket_was_cut(bc_engine *e, const bc_transfer *t) {
    bool cut = false;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < e->socket_count && !cut; i++) cut = e->sockets[i].cut && carries(&e->sockets[i], t);
    pthread_mutex_unlock(&lock);
    return cut;
}
