/* Tests the parts of the shim that keep busy servers from holding up the others: the turns of c/engine.c and the thread in c/watch.c. They get connections of their own here, on which curl reads and writes nothing. Meant for the thread sanitizer. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>

/* Catches calling pthread_cond_init on an already-initialized condition variable (POSIX UB), e.g. after fork. */
static pthread_mutex_t cond_track_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t *live_conds[64];
static size_t live_cond_count;
static atomic_bool double_cond_init;
static int checked_cond_init(pthread_cond_t *c, const pthread_condattr_t *attr) {
    pthread_mutex_lock(&cond_track_lock);
    for (size_t i = 0; i < live_cond_count; i++) if (live_conds[i] == c) double_cond_init = true;
    int rc = pthread_cond_init(c, attr);
    if (rc == 0 && live_cond_count < 64) live_conds[live_cond_count++] = c;
    pthread_mutex_unlock(&cond_track_lock);
    return rc;
}
static int checked_cond_destroy(pthread_cond_t *c) {
    pthread_mutex_lock(&cond_track_lock);
    for (size_t i = 0; i < live_cond_count; i++) if (live_conds[i] == c) { live_conds[i] = live_conds[--live_cond_count]; break; }
    int rc = pthread_cond_destroy(c);
    pthread_mutex_unlock(&cond_track_lock);
    return rc;
}

#define pthread_cond_init checked_cond_init
#define pthread_cond_destroy checked_cond_destroy
#include "../c/dial.c"

/* Stands in for curl, which the engine tells of each socket that is ready. */
static CURLMcode serve(CURLM *multi, curl_socket_t fd, int events, int *running);
#undef curl_multi_socket_action
#define curl_multi_socket_action serve
#include "../c/engine.c"
#include "../c/memory.c"
#include "../c/transfer.c"
#include "../c/trust.c"
#include "../c/watch.c"

#include <stdio.h>
#include <sys/wait.h>

#define KB 1024
#define MB (1024 * 1024)
#define MS INT64_C(1000000)

/* One test forks and goes on with threads in the child. */
const char *__tsan_default_options(void);
const char *__tsan_default_options(void) { return "die_after_fork=0"; }

static int failures;
static void expect(const char *what, bool right) {
    printf("%s  %s\n", right ? "ok  " : "FAIL", what);
    if (!right) failures++;
}

static void *flood(void *connection) {
    static const char bytes[65536];
    int fd = (int)(intptr_t)connection;
    while (write(fd, bytes, sizeof bytes) > 0) {}
    close(fd);
    return NULL;
}

/* A connection to a server that sends without end. */
static int flooded(void) {
    struct sockaddr_in here = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof here;
    int listener = socket(AF_INET, SOCK_STREAM, 0), fd = socket(AF_INET, SOCK_STREAM, 0);
    pthread_t server;
    if (bind(listener, (struct sockaddr *)&here, size) || listen(listener, 1) || getsockname(listener, (struct sockaddr *)&here, &size) || connect(fd, (struct sockaddr *)&here, size) ||
        !bc_thread_start(&server, flood, (void *)(intptr_t)accept(listener, NULL, NULL))) exit(2);
    close(listener);
    return fd;
}

static int port_of(int fd) {
    struct sockaddr_in here;
    socklen_t size = sizeof here;
    getsockname(fd, (struct sockaddr *)&here, &size);
    return ntohs(here.sin_port);
}

static bc_transfer *started(bc_engine *e) {
    bc_transfer *t = blood_curl_transfer_new(MB, MB);
    if (!t || blood_curl_transfer_start(t, e)) exit(2);
    return t;
}

/* As when curl reports that `t` can send its request on `fd`. */
static void connected(bc_transfer *t, int fd) {
    struct sockaddr_in h = {0}, p = {0};
    socklen_t hl = sizeof h, pl = sizeof p;
    char lip[INET_ADDRSTRLEN] = "127.0.0.1", rip[INET_ADDRSTRLEN] = "127.0.0.1";
    getsockname(fd, (struct sockaddr *)&h, &hl);
    getpeername(fd, (struct sockaddr *)&p, &pl);
    inet_ntop(AF_INET, &h.sin_addr, lip, sizeof lip);
    inet_ntop(AF_INET, &p.sin_addr, rip, sizeof rip);
    on_connected(t, rip, lip, ntohs(p.sin_port), ntohs(h.sin_port));
}

static void flooded_pair(int out[2]) {
    struct sockaddr_in loc = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t lsz = sizeof loc;
    int one = 1;
    for (int i = 0; i < 2; i++) {
        struct sockaddr_in srv = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t sz = sizeof srv;
        int l = socket(AF_INET, SOCK_STREAM, 0);
        if (l < 0 || bind(l, (struct sockaddr *)&srv, sz) || listen(l, 1) || getsockname(l, (struct sockaddr *)&srv, &sz)) exit(2);
        out[i] = socket(AF_INET, SOCK_STREAM, 0);
        setsockopt(out[i], SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
        setsockopt(out[i], SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
        if (out[i] < 0 || bind(out[i], (struct sockaddr *)&loc, lsz) || (i == 0 && getsockname(out[0], (struct sockaddr *)&loc, &lsz)) || connect(out[i], (struct sockaddr *)&srv, sz)) exit(2);
        pthread_t server;
        if (!bc_thread_start(&server, flood, (void *)(intptr_t)accept(l, NULL, NULL))) exit(2);
        close(l);
    }
}

static bool open_still(int fd) { return recv(fd, &(char){0}, 1, MSG_PEEK) > 0; }

/* Reads `most` bytes from `fd` in one call into curl, at the speed of a network. Whether the connection lasts. */
static bool lasts(bc_engine *e, int fd, size_t most) {
    char bytes[64 * KB];
    ssize_t n = 1;
    bc_call c;
    bc_call_enter(&c, e);
    for (size_t got = 0; n > 0 && got < most; got += (size_t)n) {
        n = read(fd, bytes, sizeof bytes);
        usleep(2000);
    }
    /* The thread gets the time to look at the last of them. */
    usleep(100000);
    bc_call_leave(&c);
    return open_still(fd);
}

static int64_t busy_ns(void) { return bc_clock_ns(CLOCK_THREAD_CPUTIME_ID); }

/* A call into curl that goes on for `seconds` of processor time, and what it does meanwhile. */
typedef struct {
    bc_engine *engine;  /* another thread has used it before */
    double seconds;
    size_t piece;       /* what it reads every hundredth of a second */
    size_t word;        /* what it hands on each time */
    bool headers;       /* hand `word` on as headers instead of body */
    bool waits;         /* `seconds` are spent without a processor */
    bool ends;          /* and another begins, each second */
    bool lasted, other_lasted;
    double used;
} spell;
static void *busy_call(void *of) {
    spell *s = of;
    char bytes[64 * KB];
    ssize_t n = 1;
    bc_engine *e = s->engine;
    bc_transfer *t = started(e), *silent = started(e);
    int fd = flooded(), other = flooded();
    bc_socket_opened(e, fd, t);
    bc_socket_opened(e, other, silent);
    connected(t, fd);
    connected(silent, other);
    bc_call c;
    bc_call_enter(&c, e);
    int64_t from = busy_ns();
    for (int i = 0; n > 0 && i < s->seconds * 100; i++) {
        n = recv(fd, bytes, s->piece, MSG_WAITALL);
        /* More than nothing, and less than the first. */
        if (i < 20) recv(other, bytes, s->piece, MSG_WAITALL);
        if (s->word && s->headers) {
            char hdr[512];
            size_t hlen = s->word < sizeof hdr ? s->word : sizeof hdr - 1;
            memset(hdr, 'a', hlen);
            memcpy(hdr, "X-H: ", 5);
            memcpy(hdr + hlen - 2, "\r\n", 2);
            t->head_left = MB;
            t->head.len = 0;
            on_head(hdr, 1, hlen, t);
        } else if (s->word) on_body(bytes, 1, s->word, t);
        if (s->ends && i % 100 == 99) bc_watch_enter(e);
        if (s->waits) usleep(10000);
        else while (busy_ns() < from + (i + 1) * 10 * MS) {}
    }
    s->used = (double)(busy_ns() - from) / 1e9;
    usleep(100000);
    bc_call_leave(&c);
    s->lasted = open_still(fd);
    s->other_lasted = open_still(other);
    bc_socket_close(e, fd);
    bc_socket_close(e, other);
    blood_curl_transfer_free(t);
    blood_curl_transfer_free(silent);
    blood_curl_engine_free(e);
    return NULL;
}
static void busy_calls(spell *all, size_t n) {
    pthread_t threads[8];
    for (size_t i = 0; i < n; i++) {
        bc_call c;
        all[i].engine = blood_curl_engine_new();
        bc_call_enter(&c, all[i].engine);
        bc_call_leave(&c);
        pthread_create(&threads[i], NULL, busy_call, &all[i]);
    }
    for (size_t i = 0; i < n; i++) pthread_join(threads[i], NULL);
}

/* What `t` is told when it ends as `code`. */
static bool told_of_flood(bc_transfer *t, CURLcode code) {
    bc_transfer_finish(t, code);
    return t->fault == BC_FAULT_FLOOD && t->code != CURLE_OK;
}

static struct {
    curl_socket_t fd;
    int times;
} served[16];
static int64_t serving_ns, longest_ns; /* what each call takes, and the next one */
static CURLMcode verdict;
static bc_engine *turning; /* the engine whose turn it is */
static uint64_t last_call;
static bool own_calls = true; /* whether each socket has been served in a call of its own */
static bc_engine *leaves; /* the engine that stops watching the first of these sockets as soon as that is served */
static bc_transfer *refuse_again;
static int timeout_calls;
static CURLMcode serve(CURLM *multi, curl_socket_t fd, int events, int *running) {
    (void)multi;
    (void)events;
    (void)running;
    if (fd == CURL_SOCKET_TIMEOUT) timeout_calls++;
    for (size_t i = 0; i < sizeof served / sizeof *served; i++)
        if (served[i].fd == fd) served[i].times++;
    if (refuse_again && fd == served[0].fd) {
        static char refused[] = "REFUSED_STREAM, retrying a fresh connect\n";
        bc_transfer *rt = refuse_again;
        refuse_again = NULL;
        on_log(rt->easy, CURLINFO_TEXT, refused, sizeof refused - 1, rt);
    }
    if (turning) {
        own_calls = own_calls && turning->calls % 2 == 1 && turning->calls != last_call;
        last_call = turning->calls;
    }
    if (leaves && fd == served[0].fd) on_socket(NULL, fd, CURL_POLL_REMOVE, leaves, NULL);
    int64_t ns = longest_ns ? longest_ns : serving_ns;
    longest_ns = 0;
    if (ns) nanosleep(&(struct timespec){.tv_sec = ns / (1000 * MS), .tv_nsec = ns % (1000 * MS)}, NULL);
    return verdict;
}

static void check_turns(void) {
    enum { SOCKETS = 9 };
    bc_engine *e = blood_curl_engine_new();
    if (!e) exit(2);
    for (int i = 0; i < SOCKETS; i++) {
        served[i].fd = flooded();
        poll(&(struct pollfd){.fd = served[i].fd, .events = POLLIN}, 1, -1);
        on_socket(NULL, served[i].fd, CURL_POLL_IN, e, NULL);
        if (i > 0) continue;
        blood_curl_engine_turn(e);
        expect("a turn serves a socket once, however much there is", served[0].times == 1);
    }
    bc_engine *two = blood_curl_engine_new();
    if (!two) exit(2);
    leaves = two;
    for (int i = 0; i < 2; i++) on_socket(NULL, served[i].fd, CURL_POLL_IN, two, NULL);
    blood_curl_engine_turn(two);
    expect("and few times more if the one before it falls silent", served[1].times > 0 && served[1].times < 4);
    leaves = NULL;
    served[0].times = served[1].times = 0;
    blood_curl_engine_free(two);
    serving_ns = 30 * MS;
    turning = e;
    blood_curl_engine_turn(e);
    turning = NULL;
    expect("the thread takes each socket of a turn for a call of its own", last_call > 0 && own_calls);
    int before = 0, never = 0;
    for (int i = 0; i < SOCKETS; i++) before += served[i].times > (i == 0);
    expect("a turn that takes long ends before it has served all", before < SOCKETS);
    for (int i = 1; i < SOCKETS; i++) blood_curl_engine_turn(e);
    for (int i = 0; i < SOCKETS; i++) never += served[i].times == 0;
    expect("sockets that are always ready leave a turn to the others", never == 0);
    serving_ns = 0;
    longest_ns = 1100 * MS;
    for (int i = 0; i < SOCKETS; i++) served[i].times = 0;
    blood_curl_engine_turn(e);
    never = 0;
    for (int i = 0; i < SOCKETS; i++) never += served[i].times == 0;
    expect("one that takes very long does not take the turn from the others", never == 0);
    expect("an engine without a failure is sound", blood_curl_engine_sound(e));
    timeout_calls = 0;
    on_timer(NULL, 0, e);
    blood_curl_engine_turn(e);
    expect("a turn serves curl's timer when due", timeout_calls == 1 && blood_curl_engine_due(e) == UINT64_MAX);
    on_timer(NULL, LONG_MAX, e);
    expect("a huge timer does not overflow", e->due_ns == INT64_MAX && blood_curl_engine_due(e) > 0 && blood_curl_engine_due(e) < UINT64_MAX);
    verdict = CURLM_INTERNAL_ERROR;
    expect("a failure ends a turn", blood_curl_engine_turn(e) == CURLM_INTERNAL_ERROR && !blood_curl_engine_sound(e));
    verdict = CURLM_OK;
    served[0].times = 0;
    expect("a broken engine runs no socket action", blood_curl_engine_turn(e) == CURLM_INTERNAL_ERROR && served[0].times == 0);
    blood_curl_engine_free(e);

    e = blood_curl_engine_new();
    int nothing = open("/dev/null", O_RDONLY);
    dup2(nothing, e->queue);
    close(nothing);
    expect("an engine without its queue is not sound", blood_curl_engine_turn(e) != CURLM_OK && !blood_curl_engine_sound(e));
    blood_curl_engine_free(e);
    for (int i = 0; i < SOCKETS; i++) close(served[i].fd);
}

static void check_refusal(void) {
    static char refused[] = "REFUSED_STREAM, retrying a fresh connect\n";
    bc_engine *e = blood_curl_engine_new();
    bc_transfer *t = started(e);
    int closed = socket(AF_INET, SOCK_STREAM, 0);
    bc_socket_opened(e, closed, t);
    bc_socket_cut(e, t);
    bc_socket_close(e, closed);
    for (int i = 0; i < 2; i++) bc_socket_opened(e, served[i].fd = socket(AF_INET, SOCK_STREAM, 0), t);
    blood_curl_engine_turn(e);
    for (int i = 0; i < 2; i++) served[i].times = 0;
    timeout_calls = 0;
    on_log(t->easy, CURLINFO_TEXT, refused, sizeof refused - 1, t);
    expect("a pending refusal wakes immediately", blood_curl_engine_due(e) == 0);
    refuse_again = t;
    blood_curl_engine_turn(e);
    expect("a second refusal during a sweep gets another look", served[0].times == 2 && served[1].times == 2 && timeout_calls == 0);
    for (int i = 0; i < 2; i++) served[i].times = 0;
    blood_curl_engine_turn(e);
    expect("once after a request was sent back, every connection gets a look", served[0].times == 0 && served[1].times == 0);
    for (int i = 0; i < 2; i++) bc_socket_close(e, served[i].fd);
    blood_curl_transfer_free(t);
    blood_curl_engine_free(e);
}

/* `n` messages of TLS for `t`, as curl reports them. */
static void messages(bc_transfer *t, const char *bytes, size_t len, int n) {
    for (int i = 0; i < n; i++) on_log(t->easy, CURLINFO_SSL_DATA_IN, (char *)bytes, len, t);
}

static void check_messages(void) {
    static const char key[] = {24, 0, 0, 1, 0}, warning[] = {1, 90}, header[] = {23, 3, 3, 1, 0}, type[] = {23};
    bc_engine *e = blood_curl_engine_new();
    bc_transfer *t = started(e), *guest = started(e), *stranger = started(e);
    int fd = flooded(), elsewhere = flooded();
    bc_socket_opened(e, fd, t);
    bc_socket_opened(e, elsewhere, stranger);
    for (int i = 0; i < 3; i++) {
        bc_call c;
        bc_call_enter(&c, e);
        messages(t, key, sizeof key, 999);
        messages(stranger, key, sizeof key, 10);
        bc_call_leave(&c);
    }
    /* To another server, the system can give out the same port a second time. */
    on_connected(stranger, (char *)"there", (char *)"here", 81, port_of(fd));
    connected(t, fd);
    connected(guest, fd);
    bc_call c;
    bc_call_enter(&c, e);
    messages(t, header, sizeof header, 9999);
    messages(t, type, sizeof type, 9999);
    messages(t, key, sizeof key, 999);
    expect("a server may send many messages of TLS, and data in as many records as it likes", open_still(fd));
    messages(t, warning, sizeof warning, 1);
    expect("but not without end", !open_still(fd));
    bc_call_leave(&c);
    bc_socket_close(e, fd);
    expect("everybody on the connection is told of it", told_of_flood(t, CURLE_OK) && told_of_flood(guest, CURLE_RECV_ERROR));
    bc_transfer_finish(stranger, CURLE_RECV_ERROR);
    expect("and nobody else", stranger->fault == BC_FAULT_NONE && open_still(elsewhere));

    /* As if the system had given its port to the next connection. */
    fd = flooded();
    snprintf(e->sockets[0].ends, sizeof e->sockets[0].ends, "here %d there 80", port_of(fd));
    bc_transfer *late = started(e);
    bc_socket_opened(e, fd, late);
    connected(late, fd);
    bc_transfer_finish(late, CURLE_OK);
    expect("a later connection with the same ends is another one", late->fault == BC_FAULT_NONE && late->code == CURLE_OK);
    /* A retry onto a fresh connection detaches from the previous shared connection. */
    static char refused[] = "REFUSED_STREAM, retrying a fresh connect\n";
    int shared = flooded(), retry_fd = flooded();
    bc_transfer *keep = started(e), *mover = started(e);
    bc_socket_opened(e, shared, keep);
    connected(keep, shared);
    connected(mover, shared);
    on_log(mover->easy, CURLINFO_TEXT, refused, sizeof refused - 1, mover);
    bc_socket_opened(e, retry_fd, mover);
    bc_call_enter(&c, e);
    messages(mover, warning, sizeof warning, 1000);
    bc_call_leave(&c);
    expect("a flood on a retried connection leaves the previous shared one open", !open_still(retry_fd) && open_still(shared));
    bc_socket_close(e, shared); bc_socket_close(e, retry_fd); bc_socket_close(e, fd); bc_socket_close(e, elsewhere);
    blood_curl_transfer_free(keep); blood_curl_transfer_free(mover); blood_curl_transfer_free(t); blood_curl_transfer_free(guest);
    blood_curl_transfer_free(stranger); blood_curl_transfer_free(late); blood_curl_engine_free(e);
}

static void check_setup(void) {
    bc_engine *e = blood_curl_engine_new();
    bc_transfer *t = started(e);
    int fd = flooded();
    bc_socket_opened(e, fd, t);
    expect("what a proxy or a certificate needs is let through", lasts(e, fd, 300 * KB));
    expect("but not more, in however many calls", !lasts(e, fd, 300 * KB));
    bc_socket_close(e, fd);
    /* The same number, for a connection that is not the engine's. */
    int again = flooded();
    if (again != fd && fcntl(fd, F_GETFD) < 0 && dup2(again, fd) == fd) { close(again); again = fd; }
    expect("a socket that has been closed is left alone", again == fd && lasts(e, again, MB));
    close(again);
    fd = flooded();
    bc_socket_opened(e, fd, t);
    connected(t, fd);
    bc_transfer_finish(t, CURLE_RECV_ERROR);
    expect("a transfer that has found another address does not hear of it", t->fault == BC_FAULT_NONE);
    bc_socket_close(e, fd);
    fd = flooded();
    bc_socket_opened(e, fd, t);
    lasts(e, fd, MB);
    bc_socket_close(e, fd);
    expect("a transfer without another address does", told_of_flood(t, CURLE_SSL_CONNECT_ERROR));
    t->fault = BC_FAULT_MEMORY;
    strcpy(t->refused, "127.0.0.1");
    fd = flooded();
    bc_socket_opened(e, fd, t);
    connected(t, fd);
    expect("a connection makes up for one that there was no memory for", t->fault == BC_FAULT_NONE && !t->refused[0]);
    bc_socket_close(e, fd);
    /* A setup-phase flood leaves no dead entry behind once its transfer is gone. */
    bc_transfer *doomed = started(e);
    fd = flooded();
    bc_socket_opened(e, fd, doomed);
    lasts(e, fd, MB);
    bc_socket_close(e, fd);
    blood_curl_transfer_free(doomed);
    expect("a cut setup connection is forgotten with its transfer", e->socket_count == 0);
    /* The transfer goes while its connection is being made, which others may wait for. */
    bc_transfer *guest = started(e);
    fd = flooded();
    bc_socket_opened(e, fd, guest);
    blood_curl_transfer_free(guest);
    bool named = false, taken = false;
    for (size_t i = 0; i < e->socket_count; i++) named = named || e->sockets[i].opener == guest;
    expect("a transfer that is gone is not told of anything", !named);
    on_connected(t, (char *)"there", (char *)"here", 80, port_of(fd) + 1);
    for (size_t i = 0; i < e->socket_count; i++) taken = taken || (e->sockets[i].fd == fd && e->sockets[i].up);
    expect("another connection is not taken for the one that it has left", !taken);
    connected(t, fd);
    expect("a connection outlives the transfer that opened it", lasts(e, fd, MB));
    bc_socket_close(e, fd);
    int pair[2];
    flooded_pair(pair);
    bc_transfer *g1 = started(e), *g2 = started(e);
    bc_socket_opened(e, pair[0], g1);
    bc_socket_opened(e, pair[1], g2);
    blood_curl_transfer_free(g1);
    blood_curl_transfer_free(g2);
    connected(t, pair[1]);
    bool first_up = false, second_up = false;
    for (size_t i = 0; i < e->socket_count; i++) {
        if (e->sockets[i].fd == pair[0]) first_up = e->sockets[i].up;
        if (e->sockets[i].fd == pair[1]) second_up = e->sockets[i].up;
    }
    expect("an adopted orphan matches both local and remote endpoints", !first_up && second_up);
    bc_socket_close(e, pair[0]);
    bc_socket_close(e, pair[1]);
    blood_curl_transfer_public_only(t, NULL, 0, 0);
    struct curl_sockaddr sa = {.family = AF_INET, .socktype = SOCK_STREAM, .addrlen = sizeof(struct sockaddr_in)};
    struct sockaddr_in *in = (struct sockaddr_in *)&sa.addr;
    in->sin_family = AF_INET; in->sin_port = htons(80); inet_pton(AF_INET, "127.0.0.1", &in->sin_addr);
    curl_socket_t bad_fd = bc_dial(t, CURLSOCKTYPE_IPCXN, &sa);
    t->fault = BC_FAULT_MEMORY; inet_pton(AF_INET, "93.184.216.34", &in->sin_addr);
    curl_socket_t pub_fd = bc_dial(t, CURLSOCKTYPE_IPCXN, &sa);
    expect("dialling a public address clears a prior refusal and fault", bad_fd == CURL_SOCKET_BAD && pub_fd != CURL_SOCKET_BAD && !t->refused[0] && t->fault == BC_FAULT_NONE);
    if (pub_fd != CURL_SOCKET_BAD) bc_socket_close(e, pub_fd);
    strcpy(t->error, "bad \xf0\x9f\x98"); bc_transfer_finish(t, CURLE_RECV_ERROR);
    bool utf8_ok = !strcmp(blood_curl_transfer_error(t), "bad ???");
    memset(t->error, 'a', sizeof t->error - 3); strcpy(t->error + sizeof t->error - 3, "\xe0\xa0"); bc_transfer_finish(t, CURLE_RECV_ERROR);
    utf8_ok = utf8_ok && !strcmp(t->error + sizeof t->error - 3, "??") && (strcpy(t->error, "\xe0\xa0X"), bc_transfer_finish(t, CURLE_RECV_ERROR), !strcmp(t->error, "??X"));
    expect("invalid and boundary-truncated UTF-8 errors are sanitized", utf8_ok);
    blood_curl_transfer_free(t); blood_curl_engine_free(e);
}

static void check_silence(void) {
    uint32_t real_version = version_number;
    spell now[] = {
        {.seconds = 3, .piece = 64 * KB}, {.seconds = 3, .piece = 16 * KB, .word = 500}, {.seconds = 3, .piece = KB}, {.seconds = 3, .piece = 64 * KB, .waits = true},
        {.seconds = 3, .piece = 64 * KB, .word = 100}, {.seconds = 3, .piece = 64 * KB, .ends = true}, {.seconds = 3, .piece = 16 * KB, .word = 57}, {.seconds = 3, .piece = 16 * KB, .word = 500, .headers = true},
    };
    version_number = 0x081200;
    busy_calls(now, 8);
    expect("a connection that keeps us busy for nothing is cut off", !now[0].lasted && now[0].used > 1.9 && now[0].used < 2.5);
    expect("some bytes of an answer now and then do not help it", !now[4].lasted);
    expect("the others in the same call are not", now[0].other_lasted);
    expect("neither is one whose answer has far more around it", now[1].lasted);
    expect("or that pads each small HTTP/2 frame to the limit", now[6].lasted);
    expect("or that sends only headers", now[7].lasted);
    expect("or that sends little", now[2].lasted);
    expect("or that only takes long", now[3].lasted);
    expect("or that takes long in many calls", now[5].lasted);
    spell then[] = {{.seconds = 3, .piece = 64 * KB}, {.seconds = 25, .piece = 64 * KB}};
    version_number = 0x080500;
    busy_calls(then, 2);
    version_number = real_version;
    expect("releases that read ahead for others may do so for longer", then[0].lasted);
    expect("but not for ever", !then[1].lasted && then[1].used < 21);
}

static void *flooded_engine(void *cut) {
    bc_engine *e = blood_curl_engine_new();
    int fd = flooded();
    *(bool *)cut = bc_watch_start() && bc_socket_opened(e, fd, NULL) && !lasts(e, fd, MB);
    bc_socket_close(e, fd);
    blood_curl_engine_free(e);
    return NULL;
}

/* What a parent and its child wait for. */
static atomic_bool forked, entered, child_gone;

/* Is on the way to an answer when the process forks, and gets it afterwards. */
static void *answered_engine(void *lasted) {
    bc_engine *e = blood_curl_engine_new();
    bc_transfer *t = started(e);
    int fd = flooded();
    char bytes[64 * KB];
    bc_socket_opened(e, fd, t);
    bc_call c;
    bc_call_enter(&c, e);
    entered = true;
    while (!forked) usleep(1000);
    connected(t, fd);
    while (!child_gone && read(fd, bytes, sizeof bytes) > 0) usleep(2000);
    bc_call_leave(&c);
    *(bool *)lasted = open_still(fd);
    bc_socket_close(e, fd);
    blood_curl_transfer_free(t);
    blood_curl_engine_free(e);
    return NULL;
}

static bool sleeps(void) {
    pthread_mutex_lock(&lock);
    bool now = asleep;
    pthread_mutex_unlock(&lock);
    return now;
}

static void check_thread(void) {
    bc_engine *e = blood_curl_engine_new();
    if (!e || !bc_watch_start()) exit(2);
    for (int i = 0; i < 100 && !sleeps(); i++) usleep(50000);
    expect("the thread sleeps while there is nothing to watch", sleeps());
    int64_t before = cpu_ns(thread);
    bc_call c;
    bc_call_enter(&c, e);
    usleep(500000);
    int64_t used = cpu_ns(thread) - before;
    bc_call_leave(&c);
    expect("it takes little time to watch a long call", before > 0 && used < 100 * MS);
    bool lasted;
    pthread_t answered;
    pthread_create(&answered, NULL, answered_engine, &lasted);
    while (!entered) usleep(1000);
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        bool cut = false;
        flooded_engine(&cut);
        /* In this time its parent reads far more than what comes before an answer. */
        usleep(300000);
        _exit(cut && !double_cond_init ? 0 : 1);
    }
    forked = true;
    int status = -1;
    waitpid(child, &status, 0);
    child_gone = true;
    pthread_join(answered, NULL);
    expect("a child process has a thread of its own", status == 0 && !double_cond_init);
    expect("which leaves the connections of its parent alone", lasted);
    bool cut[8], all = true;
    pthread_t threads[8];
    for (int i = 0; i < 8; i++) pthread_create(&threads[i], NULL, flooded_engine, &cut[i]);
    for (int i = 0; i < 8; i++) all = !pthread_join(threads[i], NULL) && cut[i] && all;
    expect("many engines are looked after at a time", all);
    blood_curl_engine_free(e);
}
int main(void) {
    signal(SIGPIPE, SIG_IGN); alarm(200);
    check_turns(); check_refusal(); check_messages(); check_setup(); check_silence(); check_thread();
    return failures > 0;
}
