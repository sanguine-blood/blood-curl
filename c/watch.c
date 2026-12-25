/* While bytes keep coming, a TLS library goes on with a handshake, and curl with the body of a proxy's refusal, without a look at the time. A server that sends faster than they read keeps the call for itself, and with it every other transfer of the engine. So one thread for the whole process looks at the calls that take long, and shuts down a connection from which curl reads much and gets nothing. */
#include "shim.h"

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
/* What curl may read from a connection in one call beyond what it hands on. With HTTP/2 it can have a few MB in its hands for other transfers. */
#define UNHEARD_MAX (8 * 1024 * 1024)
/* What releases 8.1 to 8.6 can have for each of the others, since they read on until the answer that they are after is there. */
#define HOARD_MAX (10 * 1024 * 1024)
/* A flood need not be large. The messages with which TLS says nothing take a few hundred nanoseconds of processor time for each byte, and a body takes far less than 100 without any help from the hardware. So one that is this slow is cut off after a few looks, unless it is too small to tell. */
#define FLOOD_NS_PER_BYTE 100
#define FLOOD_MIN (64 * 1024)
#define FLOOD_LOOKS 4

/* Held while the thread is started or stopped, and never by the thread itself. Comes before `lock`. */
static pthread_mutex_t life = PTHREAD_MUTEX_INITIALIZER;
static bool running;
static pthread_t thread;

/* For what follows and for the parts of an engine that shim.h says so about. Whoever holds it takes no other lock and calls nothing of curl's. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake;
static bc_engine *engines;
static uint32_t clients;
static bool asleep, stopping;

/* How much curl has read from a socket: what has come, less what still waits. 0 if the system does not tell, as in gVisor. */
static uint64_t bytes_read(curl_socket_t fd) {
    uint64_t came = 0;
    int waiting = 0;
#ifdef __APPLE__
    struct tcp_connection_info info;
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

/* Whether `s` is a flood, after another look at it. */
static bool floods(const bc_engine *e, const bc_socket *s) {
    if (!s->up) return s->read_last > SETUP_MAX;
    uint32_t version = blood_curl_version_number();
    int64_t most = UNHEARD_MAX + (version >= 0x080100 && version < 0x080700 ? (int64_t)e->transfers * HOARD_MAX : 0);
    int64_t got = (int64_t)(s->read_last - s->read_before);
    /* `heard` moves on between the two, which here makes the result smaller. */
    int64_t unheard = got - (int64_t)(e->heard - e->heard_before);
    return unheard > most || (unheard > FLOOD_MIN && s->grew >= FLOOD_LOOKS && s->cost_ns / FLOOD_NS_PER_BYTE > got);
}

/* Unlike a close, this can be done from another thread. curl finds the connection ended. */
static void cut_off(bc_socket *s) {
    static char rest[65536];
    s->cut = true;
    shutdown(s->fd, SHUT_RDWR);
    /* On Linux curl would still get everything that has come before, which can be 6 MB. */
    while (recv(s->fd, rest, sizeof rest, MSG_DONTWAIT) > 0) {}
}

/* Cuts off what keeps `e` busy. Whether it is in a call at all. */
static bool look(bc_engine *e) {
    if (e->calls % 2 == 0) return false;
    if (e->looked_at != e->calls) {
        /* Most calls are over by the next time, and not worth a closer look. */
        e->looked_at = e->calls;
        e->looks = 0;
        return true;
    }
    bool first = e->looks++ == 0;
    int64_t cpu = cpu_ns(e->caller);
    if (first) e->heard_before = e->heard;
    for (size_t i = 0; i < e->socket_count; i++) {
        bc_socket *s = &e->sockets[i];
        if (s->fd < 0) continue;
        uint64_t got = bytes_read(s->fd);
        if (first) {
            s->read_before = got;
            s->grew = 0;
            s->cost_ns = 0;
        } else if (got > s->read_last) {
            s->grew++;
            s->cost_ns += cpu - e->cpu_last;
        }
        s->read_last = got;
        if (s->cut || floods(e, s)) cut_off(s);
    }
    e->cpu_last = cpu;
    return true;
}

/* Waits for `wake`, but not for long. */
static void tick(void) {
#ifdef __APPLE__
    pthread_cond_timedwait_relative_np(&wake, &lock, &(struct timespec){.tv_nsec = TICK_NS});
#else
    struct timespec end;
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_nsec += TICK_NS;
    if (end.tv_nsec >= 1000000000) {
        end.tv_nsec -= 1000000000;
        end.tv_sec++;
    }
    pthread_cond_timedwait(&wake, &lock, &end);
#endif
}

static void *watch(void *unused) {
    (void)unused;
    pthread_mutex_lock(&lock);
    while (!stopping) {
        bool busy = false;
        for (bc_engine *e = engines; e; e = e->next) busy = look(e) || busy;
        /* Whoever makes the next call wakes it, which is no more than once in a tick. */
        asleep = !busy;
        while (asleep && !stopping) pthread_cond_wait(&wake, &lock);
        if (!stopping) tick();
    }
    asleep = false;
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void before_fork(void) {
    pthread_mutex_lock(&life);
    pthread_mutex_lock(&lock);
}

static void after_fork(void) {
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&life);
}

/* Only the thread that forked goes on in the child, and that one was not in a call. Its next transfer starts a thread again. */
static void after_fork_in_child(void) {
    running = asleep = false;
    for (bc_engine *e = engines; e; e = e->next) e->calls += e->calls % 2;
    after_fork();
}

static void mind_forks(void) { pthread_atfork(before_fork, after_fork, after_fork_in_child); }

bool bc_thread_start(pthread_t *out, void *(*run)(void *), void *user) {
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int rc = pthread_create(out, NULL, run, user);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return rc == 0;
}

bool bc_watch_start(void) {
    static pthread_once_t forks = PTHREAD_ONCE_INIT;
    pthread_once(&forks, mind_forks);
    pthread_mutex_lock(&life);
    if (!running) {
        pthread_condattr_t how;
        pthread_condattr_init(&how);
#ifndef __APPLE__
        pthread_condattr_setclock(&how, CLOCK_MONOTONIC);
#endif
        pthread_cond_init(&wake, &how);
        pthread_condattr_destroy(&how);
        running = bc_thread_start(&thread, watch, NULL);
    }
    bool now = running;
    pthread_mutex_unlock(&life);
    return now;
}

void blood_curl_client_open(void) {
    pthread_mutex_lock(&lock);
    clients++;
    pthread_mutex_unlock(&lock);
}

void bc_watch_add(bc_engine *e) {
    pthread_mutex_lock(&lock);
    e->next = engines;
    engines = e;
    pthread_mutex_unlock(&lock);
}

/* Takes `e` off, or a client if it is NULL. */
static void take_off(bc_engine *e) {
    pthread_mutex_lock(&life);
    pthread_mutex_lock(&lock);
    if (e) {
        bc_engine **at = &engines;
        while (*at != e) at = &(*at)->next;
        *at = e->next;
    } else {
        clients--;
    }
    bool last = running && !engines && !clients;
    if (last) {
        stopping = true;
        pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&lock);
    if (last) {
        pthread_join(thread, NULL);
        pthread_cond_destroy(&wake);
        running = stopping = false;
    }
    pthread_mutex_unlock(&life);
}

void blood_curl_client_close(void) { take_off(NULL); }

void bc_watch_remove(bc_engine *e) { take_off(e); }

void bc_watch_enter(bc_engine *e) {
    pthread_mutex_lock(&lock);
    e->calls++;
    e->caller = pthread_self();
    bool sleeper = asleep;
    asleep = false;
    pthread_mutex_unlock(&lock);
    if (sleeper) pthread_cond_signal(&wake);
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

void bc_socket_up(bc_engine *e, const bc_transfer *t, int port) {
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < e->socket_count; i++) {
        bc_socket *s = &e->sockets[i];
        if (s->up) continue;
        /* The port is in the same place for both kinds of address. The transfer that opened the connection may have been given up since, and others use it. */
        struct sockaddr_in6 here = {0};
        socklen_t size = sizeof here;
        getsockname(s->fd, (struct sockaddr *)&here, &size);
        if (s->opener != t && ntohs(here.sin6_port) != port) continue;
        s->opener = NULL;
        /* What was cut off when the transfer tried another address does not matter any more. */
        if (s->fd < 0) continue;
        s->up = true;
        memcpy(s->ends, t->ends, sizeof s->ends);
    }
    pthread_mutex_unlock(&lock);
}

int bc_socket_close(void *user, curl_socket_t fd) {
    bc_engine *e = user;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < e->socket_count; i++) {
        bc_socket *s = &e->sockets[i];
        if (s->fd != fd) continue;
        /* One that was cut off stays, for the transfers that are yet to hear of it. */
        if (s->cut) s->fd = -1;
        else *s = e->sockets[--e->socket_count];
        break;
    }
    pthread_mutex_unlock(&lock);
    /* Only now can its number stand for something else. */
    return close(fd);
}

bool bc_socket_was_cut(bc_engine *e, const bc_transfer *t) {
    bool cut = false;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < e->socket_count && !cut; i++) {
        const bc_socket *s = &e->sockets[i];
        cut = s->cut && (s->up ? !strcmp(s->ends, t->ends) : s->opener == t);
    }
    pthread_mutex_unlock(&lock);
    return cut;
}
