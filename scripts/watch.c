/* Tests the parts of the shim that keep busy servers from holding up the others: the turns of c/engine.c and the thread in c/watch.c. They get connections of their own here, and curl has no part in it. Meant for the thread sanitizer, which also tells when a thread is left behind. */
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
    pthread_detach(server);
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
static void connected(bc_transfer *t, int fd) { on_connected(t, (char *)"there", (char *)"here", 80, port_of(fd)); }

/* Keeps the processor busy for `ns`. */
static void work(int64_t ns) {
    for (int64_t end = bc_clock_ns(CLOCK_THREAD_CPUTIME_ID) + ns; bc_clock_ns(CLOCK_THREAD_CPUTIME_ID) < end;) {}
}

/* How curl reads in one call: how much, in what pieces, how much of each it keeps, and what it spends on them. */
typedef struct {
    size_t most, piece, kept;
    int64_t work_ns;
    int sleep_us;
} pace;
/* A body at the speed of a network. */
#define PLAIN(n) (pace){.most = (n), .piece = 64 * KB, .sleep_us = 2000}
/* Messages of TLS that say nothing. */
#define COSTLY(n) (pace){.most = (n), .piece = 4 * KB, .work_ns = 4 * KB * 300}

/* Reads from `fd` in one call into curl and hands it on to `t`, if there is one. Whether the connection lasted. */
static bool lasts(bc_engine *e, int fd, pace p, bc_transfer *t) {
    char bytes[64 * KB];
    ssize_t n = 1;
    bc_call c;
    bc_call_enter(&c, e);
    for (size_t got = 0; n > 0 && got < p.most; got += (size_t)n) {
        n = read(fd, bytes, p.piece);
        if (n > 0 && t) {
            on_body(bytes, 1, (size_t)n - p.kept, t);
            bc_buffer_reset(&t->body);
        }
        work(p.work_ns);
        if (p.sleep_us) usleep((useconds_t)p.sleep_us);
    }
    /* The thread gets the time to look at the last of them. */
    usleep(100000);
    bc_call_leave(&c);
    return n > 0 && !(recv(fd, bytes, 1, MSG_PEEK) < 1);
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
static int64_t serving_ns;
static CURLMcode verdict;
static bc_engine *leaves; /* the engine that stops watching the first of these sockets as soon as that is served */
static CURLMcode serve(CURLM *multi, curl_socket_t fd, int events, int *running) {
    (void)multi;
    (void)events;
    (void)running;
    for (size_t i = 0; i < sizeof served / sizeof *served; i++)
        if (served[i].fd == fd) served[i].times++;
    if (leaves && fd == served[0].fd) on_socket(NULL, fd, CURL_POLL_REMOVE, leaves, NULL);
    if (serving_ns) nanosleep(&(struct timespec){.tv_nsec = serving_ns}, NULL);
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
    served[1].times = 0;
    blood_curl_engine_free(two);
    serving_ns = 30 * MS;
    blood_curl_engine_turn(e);
    int before = 0, never = 0;
    for (int i = 0; i < SOCKETS; i++) before += served[i].times > (i == 0);
    expect("a turn that takes long ends before it has served all", before < SOCKETS);
    for (int i = 1; i < SOCKETS; i++) blood_curl_engine_turn(e);
    for (int i = 0; i < SOCKETS; i++) never += served[i].times == 0;
    expect("sockets that are always ready leave a turn to the others", never == 0);
    expect("an engine without a failure is sound", blood_curl_engine_sound(e));
    verdict = CURLM_INTERNAL_ERROR;
    expect("a failure ends a turn", blood_curl_engine_turn(e) == CURLM_INTERNAL_ERROR && !blood_curl_engine_sound(e));
    blood_curl_engine_free(e);

    e = blood_curl_engine_new();
    int nothing = open("/dev/null", O_RDONLY);
    dup2(nothing, e->queue);
    close(nothing);
    expect("an engine without its queue is not sound", blood_curl_engine_turn(e) != CURLM_OK && !blood_curl_engine_sound(e));
    blood_curl_engine_free(e);
    for (int i = 0; i < SOCKETS; i++) close(served[i].fd);
}

static void check_floods(void) {
    bc_engine *e = blood_curl_engine_new();
    if (!e || !bc_watch_start()) exit(2);

    bc_transfer *t = started(e);
    int fd = flooded();
    bc_socket_opened(e, fd, t);
    expect("what a proxy or a certificate needs is let through", lasts(e, fd, PLAIN(MB / 4), NULL));
    expect("a flood before the request can go out is cut off", !lasts(e, fd, PLAIN(2 * MB), NULL));
    bc_socket_close(e, fd);

    /* The same number, for a connection that is not the engine's. */
    int again = flooded();
    expect("a socket that has been closed is left alone", again == fd && lasts(e, again, PLAIN(20 * MB), NULL));
    close(again);

    fd = flooded();
    bc_socket_opened(e, fd, t);
    connected(t, fd);
    t->fault = BC_FAULT_NONE;
    bc_transfer_finish(t, CURLE_RECV_ERROR);
    expect("a transfer that has found another address does not hear of it", t->fault == BC_FAULT_NONE);
    bc_socket_close(e, fd);

    fd = flooded();
    bc_socket_opened(e, fd, t);
    expect("what comes before the request can take its time", lasts(e, fd, (pace){.most = 300 * KB, .piece = 4 * KB, .work_ns = 4 * KB * 1000}, NULL));
    expect("but not go on for ever", !lasts(e, fd, COSTLY(MB), NULL));
    bc_socket_close(e, fd);
    expect("its transfer is told of it", told_of_flood(t, CURLE_SSL_CONNECT_ERROR));
    t->fault = BC_FAULT_MEMORY;

    fd = flooded();
    bc_socket_opened(e, fd, t);
    connected(t, fd);
    expect("a connection makes up for one that there was no memory for", t->fault == BC_FAULT_NONE);
    expect("an answer can be as long as it likes", lasts(e, fd, PLAIN(40 * MB), t));
    expect("and as slow", lasts(e, fd, COSTLY(MB), t));
    expect("what frames it takes is not much for its size", lasts(e, fd, (pace){.most = 40 * MB, .piece = 64 * KB, .kept = KB, .work_ns = 64 * KB * 20}, t));
    bool calls = true;
    for (int i = 0; i < 4; i++) calls = lasts(e, fd, PLAIN(6 * MB), NULL) && calls;
    expect("each call may read a few MB for itself", calls);
    expect("time without a processor does not count", lasts(e, fd, (pace){.most = 400 * KB, .piece = 8 * KB, .sleep_us = 10000}, NULL));
    uint32_t real_version = version_number;
    version_number = 0x080500;
    expect("releases that read ahead for others may do so", lasts(e, fd, PLAIN(16 * MB), NULL));
    version_number = real_version;
    bc_transfer *guest = started(e), *stranger = started(e);
    connected(guest, fd);
    int elsewhere = flooded();
    bc_socket_opened(e, elsewhere, stranger);
    connected(stranger, elsewhere);
    expect("a flood after that is cut off as well", !lasts(e, fd, PLAIN(24 * MB), NULL));
    bc_socket_close(e, fd);
    expect("everybody on the connection is told of it", told_of_flood(t, CURLE_OK) && told_of_flood(guest, CURLE_RECV_ERROR));
    bc_transfer_finish(stranger, CURLE_RECV_ERROR);
    expect("and nobody else", stranger->fault == BC_FAULT_NONE);
    expect("one that keeps us busy with little is cut off soon", !lasts(e, elsewhere, COSTLY(4 * MB), NULL));

    /* The transfer goes while its connection is being made, which others may wait for. */
    fd = flooded();
    bc_socket_opened(e, fd, guest);
    blood_curl_transfer_free(guest);
    bool named = false;
    for (size_t i = 0; i < e->socket_count; i++) named = named || e->sockets[i].opener == guest;
    expect("a transfer that is gone is not told of anything", !named);
    connected(t, fd);
    expect("a connection outlives the transfer that opened it", lasts(e, fd, PLAIN(20 * MB), t));
    bc_socket_close(e, fd);
    bc_socket_close(e, elsewhere);
    blood_curl_transfer_free(t);
    blood_curl_transfer_free(stranger);
    blood_curl_engine_free(e);
}

static void *flooded_engine(void *cut) {
    bc_engine *e = blood_curl_engine_new();
    int fd = flooded();
    *(bool *)cut = bc_watch_start() && bc_socket_opened(e, fd, NULL) && !lasts(e, fd, PLAIN(20 * MB), NULL);
    bc_socket_close(e, fd);
    blood_curl_engine_free(e);
    return NULL;
}

static void *answered_engine(void *lasted) {
    bc_engine *e = blood_curl_engine_new();
    bc_transfer *t = started(e);
    int fd = flooded();
    *(bool *)lasted = bc_socket_opened(e, fd, t);
    connected(t, fd);
    *(bool *)lasted = *(bool *)lasted && lasts(e, fd, PLAIN(60 * MB), t);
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
    blood_curl_client_open();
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
    usleep(200000);
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        bool cut = false;
        flooded_engine(&cut);
        /* In this time its parent reads far more than any call may keep to itself. */
        usleep(600000);
        _exit(cut ? 0 : 1);
    }
    int status = -1;
    waitpid(child, &status, 0);
    pthread_join(answered, NULL);
    expect("a child process has a thread of its own", status == 0);
    expect("which leaves the connections of its parent alone", lasted);

    bool cut[8], all = true;
    pthread_t threads[8];
    for (int i = 0; i < 8; i++) pthread_create(&threads[i], NULL, flooded_engine, &cut[i]);
    for (int i = 0; i < 8; i++) all = !pthread_join(threads[i], NULL) && cut[i] && all;
    expect("many engines are looked after at a time", all);

    blood_curl_engine_free(e);
    expect("the thread stays for as long as there is a client", running && !engines);
    e = blood_curl_engine_new();
    blood_curl_client_close();
    expect("or an engine", running);
    blood_curl_engine_free(e);
    expect("and goes with the last of them", !running);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    alarm(100);
    check_turns();
    check_floods();
    check_thread();
    return failures > 0;
}
