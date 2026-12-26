/* The part of blood-curl that has to be C: curl's callbacks, its variadic setopt, and one readiness descriptor for all the sockets of a multi handle. Decisions belong to the Blood side. */
#ifndef BLOOD_CURL_SHIM_H
#define BLOOD_CURL_SHIM_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <curl/curl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#if LIBCURL_VERSION_NUM < 0x075000
#error "blood-curl needs libcurl 7.80.0 or newer"
#endif

/* memory.c */

/* Bytes in order: written at `len`, read at `at`. */
typedef struct {
    uint8_t *bytes;
    size_t len;
    size_t at;
    size_t cap;
} bc_buffer;

/* Appends, or changes nothing and returns false when memory runs out. */
bool bc_buffer_add(bc_buffer *b, const void *bytes, size_t n);
/* Moves up to `cap` unread bytes to `out`. */
size_t bc_buffer_take(bc_buffer *b, uint8_t *out, size_t cap);
/* Forgets the content but keeps the memory. */
void bc_buffer_reset(bc_buffer *b);
void bc_buffer_free(bc_buffer *b);
/* Zeroes `n` bytes in a way the compiler may not drop. */
void bc_wipe(void *p, size_t n);
/* Zeroes `n` bytes in a way the compiler may not drop, then frees them. */
void bc_wipe_free(void *p, size_t n);
/* Copies `text` with a NUL behind it. Refuses text that has a NUL inside, which curl would cut short. */
CURLcode bc_text_copy(const uint8_t *text, size_t n, char **out);
/* curl_global_init with an allocator that wipes every block curl frees. If the program started curl earlier, curl keeps the allocator it got then, and its own copies are not wiped. */
CURLcode bc_wiping_init(void);

/* engine.c */

/* The addresses and ports of a connection, ours first. */
typedef char bc_ends[128];

typedef struct bc_transfer bc_transfer;

/* A socket that curl has open, or had when it was cut off. */
typedef struct {
    curl_socket_t fd;    /* -1 for one that is closed */
    bc_transfer *opener; /* until it is up, and for as long as that is there */
    bool up;             /* past the point where a request can go out on it */
    bool cut;            /* shut down for sending without end */
    uint64_t read; /* what curl had read from it when `seen_heard` was noted */
    bc_ends ends;  /* once it is up */
} bc_socket;

typedef struct bc_engine bc_engine;
struct bc_engine {
    CURLM *multi;
    int queue;
    int64_t due_ns; /* when curl wants its timeout call, on CLOCK_MONOTONIC; negative for never */
    bc_transfer *left; /* freed by the caller, but not yet by curl, which would have waited for a name lookup */
    bool broken; /* a turn has failed, or a socket could not be watched */
    bool refused; /* a server has sent a request back and open connections still need another look */
    atomic_uint_least64_t heard; /* bytes of answers (headers and bodies) that curl has handed on */
    /* The rest is under the lock in watch.c. Only the thread that uses the engine changes the list. */
    bc_socket *sockets;
    size_t socket_count;
    size_t socket_room;
    bc_engine *next;
    uint64_t calls; /* odd during a call into curl */
    pthread_t caller; /* who made it */
    /* What the thread found when that call was new to it, or when it last had to judge it. */
    uint64_t seen_call;
    uint64_t seen_heard;
    int64_t seen_cpu; /* how long the caller had had a processor */
};

/* Goes around every call in which curl can read or write. Has it watched, and keeps a write to a closed peer from killing the process, whatever the program did with SIGPIPE. */
typedef struct {
    bc_engine *engine;
    sigset_t old;
    bool pending;
} bc_call;
/* `e` can be NULL. */
void bc_call_enter(bc_call *c, bc_engine *e);
void bc_call_leave(bc_call *c);

/* Ensures libcurl is initialized with our wiping allocator and SSL backend before any handle is created. */
bool bc_start_curl(void);
int64_t bc_clock_ns(clockid_t id);

const char *blood_curl_version(void);
/* 0x075000 for 7.80.0. */
uint32_t blood_curl_version_number(void);
/* How long the computer has been running, the time included that it slept. Blood's own clock stands still meanwhile. */
uint64_t blood_curl_uptime_ns(void);
bc_engine *blood_curl_engine_new(void);
/* Leaves it to a thread to wait for lookups that are still running. */
void blood_curl_engine_free(bc_engine *e);
/* The most connections to have open to one server at a time. Transfers beyond that wait for one. */
CURLMcode blood_curl_engine_host_limit(bc_engine *e, uint32_t n);
/* The descriptor that is readable when a socket needs the engine's attention. It belongs to the engine. */
int blood_curl_engine_queue(const bc_engine *e);
/* Does the work that can be done without waiting, or some of it if there is much. The descriptor is readable, or blood_curl_engine_due returns 0, then. After a failure, all that is left to do is to free the transfers and the engine. */
CURLMcode blood_curl_engine_turn(bc_engine *e);
/* Whether another transfer can use it. */
bool blood_curl_engine_sound(const bc_engine *e);
/* Nanoseconds until curl wants a turn even if no socket is ready. UINT64_MAX for never. */
uint64_t blood_curl_engine_due(const bc_engine *e);
const char *blood_curl_engine_error(CURLMcode code);
/* Whether the server has closed a connection that an earlier transfer opened. curl looks too before it takes one again, but newer releases, 8.18 included, take an HTTP/2 connection whose end they have just read. */
bool bc_engine_hung_up(const bc_engine *e, const bc_ends ends);

/* watch.c */

/* pthread_create for a thread of the library's own, which nobody waits for and which leaves all signals to the program's. */
bool bc_thread_start(pthread_t *out, void *(*run)(void *), void *user);
/* Starts the thread that ends floods, if it is not there. It stays, and sleeps while nobody is in a call. */
bool bc_watch_start(void);
/* Serializes non-atomic FD_CLOEXEC socket creation against concurrent fork() via the atfork mutex. Known limitation on macOS: posix_spawn() without POSIX_SPAWN_CLOEXEC_DEFAULT does not run pthread_atfork handlers and is not covered by this lock. */
void bc_fork_lock(void);
void bc_fork_unlock(void);
/* The engines that there are. */
void bc_watch_add(bc_engine *e);
void bc_watch_remove(bc_engine *e);
/* Again before the leave, it ends one call and begins another. */
void bc_watch_enter(bc_engine *e);
void bc_watch_leave(bc_engine *e);
/* Adds to the engine's sockets, or returns false when memory runs out. */
bool bc_socket_opened(bc_engine *e, curl_socket_t fd, bc_transfer *opener);
/* `t` can send its request, on the connection with those endpoints. */
void bc_socket_up(bc_engine *e, const bc_transfer *t, const char *local_ip, int local_port, const char *remote_ip, int remote_port);
/* `t` is being freed. Clears its opener pointer, and drops any cut setup socket already closed. */
void bc_socket_forget(bc_engine *e, const bc_transfer *t);
/* CURLOPT_CLOSESOCKETFUNCTION, with the engine as its data. */
int bc_socket_close(void *user, curl_socket_t fd);
/* Cuts off the connection that `t` is on, or is making. */
void bc_socket_cut(bc_engine *e, const bc_transfer *t);
/* Shuts down a live connection that `t` is on without marking it as a flood, so curl will not reuse it. */
void bc_socket_drop(bc_engine *e, const bc_transfer *t);
/* Whether that has been done to it. */
bool bc_socket_was_cut(bc_engine *e, const bc_transfer *t);

/* transfer.c */

/* Why we stopped a transfer. curl only reports that writing failed, or that the connection has closed. */
enum { BC_FAULT_NONE, BC_FAULT_MEMORY, BC_FAULT_HEAD_SIZE, BC_FAULT_FLOOD, BC_FAULT_CODING };

struct bc_transfer {
    CURL *easy;
    bc_engine *home; /* set while the engine's multi handle holds `easy` */
    bc_transfer *next; /* in the engine's `left` */
    struct curl_slist *headers;
    uint8_t *upload;
    size_t upload_len;
    bc_buffer head;
    bc_buffer body;
    size_t head_left; /* bytes of header lines still accepted */
    size_t high_water;
    size_t peak;
    long verify;
    CURLcode code;
    uint8_t fault;
    bool public_only;
    uint8_t proxy[16]; /* its address, which `public_only` lets through */
    size_t proxy_len;  /* 0 if it has a name instead */
    uint16_t proxy_port;
    bool once;    /* must not go out again after something of it was written */
    bool veiled;  /* `written` cannot rely on curl's log */
    bool stopped; /* kept from going out, either for that or because the server had closed the connection */
    bool looking_up; /* curl may be looking up a name for it */
    bool waits;      /* curl does not let go of it during a lookup */
    bool dialled; /* curl opened a connection for it */
    bool sent;
    bool written;
    bool answered;
    bool head_done;
    bool paused;
    bool closing; /* freed as far as the caller is concerned: it must not go out, and the rest of the body is thrown away */
    bool done; /* If blood_curl_transfer_read has set it, curl may still be at work on the transfer. It has to be freed before the engine's next turn, which can crash otherwise. */
    bool kept;
    bool reused;
    bool shares;
    bool alpn_known;
    bool torn;
    bool has_header;
    bool last_framing;
    bool cl_nonzero;
    bool suspect_head;
    uint8_t cl_count;
    uint8_t te_count;
    uint64_t told_in; /* the last call into curl in which a message of TLS came for it */
    uint32_t messages; /* and how many did */
    bc_ends ends;
    char refused[INET6_ADDRSTRLEN]; /* the last address that `public_only` kept us from */
    char error[CURL_ERROR_SIZE];
};

/* Mirrored by `Progress` in native.blood. */
typedef struct {
    uint64_t waiting;  /* body bytes ready to be read */
    uint64_t peak;     /* the most that ever waited */
    uint64_t head_len; /* bytes buffered for the current head; size of the final head once `head` is set, until taken */
    int64_t verify;    /* CURLINFO_SSL_VERIFYRESULT, or its counterpart for the proxy if that is where it went wrong */
    CURLcode code;     /* the outcome */
    uint8_t sent; /* connected, and past the point where the request goes out */
    uint8_t head; /* the final head is complete */
    uint8_t done; /* set together with verify, code, kept and reused */
    uint8_t kept;   /* the connection outlived the transfer and can carry another */
    uint8_t reused; /* curl opened no connection for it */
    uint8_t fault;
    uint8_t written; /* something of the request may have reached the server. With TLS it takes blood_curl_transfer_send_once to know. */
    uint8_t shares; /* others can use the connection at the same time */
    uint8_t torn; /* The other side of TLS had not said that it ends when curl was about to close the connection. curl can call that a success. */
    uint8_t answered; /* at least one byte of a response head arrived, interim heads included */
} bc_progress;

_Static_assert(sizeof(void *) == 8 && sizeof(size_t) == 8 && sizeof(long) == 8, "blood-curl FFI assumes 64-bit LP64");
_Static_assert(sizeof(CURLcode) == 4 && sizeof(CURLMcode) == 4, "blood-curl FFI assumes 32-bit curl error enums");
_Static_assert(sizeof(bc_progress) == 48 && offsetof(bc_progress, code) == 32 && offsetof(bc_progress, answered) == 45, "bc_progress must match Progress in native.blood");

/* `high_water`: unread body bytes at which the socket is left alone until the reader catches up. `head_max`: the most bytes of header lines to accept in a response, interim heads and trailers included. */
bc_transfer *blood_curl_transfer_new(size_t high_water, size_t head_max);
/* Must come before the free of the engine it was started on. */
void blood_curl_transfer_free(bc_transfer *t);
/* Frees it now, even if that means waiting for a lookup. */
void bc_transfer_end(bc_transfer *t);
/* Options go by the name libcurl documents, without CURLOPT_. */
CURLcode blood_curl_transfer_set_number(bc_transfer *t, const char *name, int64_t value);
CURLcode blood_curl_transfer_set_text(bc_transfer *t, const char *name, const uint8_t *text, size_t n);
/* Takes a text option back to nothing, which can differ from what curl starts with. */
CURLcode blood_curl_transfer_unset(bc_transfer *t, const char *name);
CURLcode blood_curl_transfer_add_header(bc_transfer *t, const uint8_t *line, size_t n);
CURLcode blood_curl_transfer_set_upload(bc_transfer *t, const uint8_t *bytes, size_t n);
/* Keeps curl from sending the request a second time by itself if the server may have received something of the first. The transfer then ends as if the server had closed the connection without an answer. `tls`: there can be TLS on the way, to the server or to a proxy. */
void blood_curl_transfer_send_once(bc_transfer *t, bool tls);
CURLMcode blood_curl_transfer_start(bc_transfer *t, bc_engine *e);
/* Shuts down a non-multiplexed live connection after a malformed response so curl cannot reuse it in a batch. */
void blood_curl_transfer_poison(bc_transfer *t);
void blood_curl_transfer_look(const bc_transfer *t, bc_progress *out);
size_t blood_curl_transfer_take_head(bc_transfer *t, uint8_t *out, size_t cap);
size_t blood_curl_transfer_read(bc_transfer *t, uint8_t *out, size_t cap);
const char *blood_curl_transfer_error(const bc_transfer *t);
const char *blood_curl_option_error(CURLcode code);
/* Notes how `t` ended, as long as curl can still tell. */
void bc_transfer_finish(bc_transfer *t, CURLcode code);
/* Whether the request may go out, asked before each connection that curl makes or takes for it. */
bool bc_transfer_may_go_out(bc_transfer *t);

/* dial.c */

/* Whether an address, 4 or 16 bytes in network order, is one that `public_only` rules out. */
bool blood_curl_address_private(const uint8_t *address, size_t n);
/* Keeps the transfer from connecting to any address that is not public, except for its proxy at `port` of the host `proxy`. Port 0 is for no proxy. The check is made on the very address that would be dialled, so a name cannot resolve to something else in between, and curl cannot leave the proxy out unnoticed. */
void blood_curl_transfer_public_only(bc_transfer *t, const uint8_t *proxy, size_t n, uint16_t port);
/* The address in `refused`, or "". */
const char *blood_curl_transfer_refused(const bc_transfer *t);
/* CURLOPT_OPENSOCKETFUNCTION, with the transfer as its data. */
curl_socket_t bc_dial(void *user, curlsocktype purpose, struct curl_sockaddr *to);

/* trust.c */

/* Keeps the operating system from vouching for certificates that the transfer's own CA file does not cover. */
CURLcode blood_curl_transfer_shun_system(bc_transfer *t);
/* Turns a verify result that the above disguised back into the real one, along with the message in `error`. */
void bc_trust_reveal(bc_transfer *t);
/* Looks at the TLS connection that the request is about to go out on, if it is one. */
void bc_tls_meet(bc_transfer *t);
/* Looks at it again when the transfer is over and curl has yet to close it. Sets `torn`. */
void bc_tls_part(bc_transfer *t);

#endif
