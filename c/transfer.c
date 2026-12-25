#include "shim.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Whether `line` is a Transfer-Encoding other than plain chunked. Releases before 8.1 undo others unasked, once for each time that they are named, and a small body can come out huge. */
static bool codes_body(const char *line, size_t n) {
    static const char name[] = "transfer-encoding:", chunked[] = "chunked";
    size_t from = sizeof name - 1;
    if (n < from || strncasecmp(line, name, from)) return false;
    while (from < n && isspace((unsigned char)line[from])) from++;
    while (n > from && isspace((unsigned char)line[n - 1])) n--;
    return n - from != sizeof chunked - 1 || strncasecmp(line + from, chunked, n - from);
}

/* Whether the head that is coming in is followed by another. curl takes one with 101 for the last. */
static bool is_interim(const bc_transfer *t) {
    long status = 0;
    curl_easy_getinfo(t->easy, CURLINFO_RESPONSE_CODE, &status);
    return status < 200 && status != 101;
}

static size_t on_head(char *line, size_t size, size_t count, void *user) {
    bc_transfer *t = user;
    size_t n = size * count;
    /* Trailers come through here too, after the body. They count against `head_left`, since curl remembers every one, and are not added to `head`. */
    if (n > t->head_left) {
        t->fault = BC_FAULT_HEAD_SIZE;
        return 0;
    }
    t->head_left -= n;
    if (!t->head_done && codes_body(line, n) && !is_interim(t)) {
        t->fault = BC_FAULT_CODING;
        return 0;
    }
    if (!t->head_done && !bc_buffer_add(&t->head, line, n)) {
        t->fault = BC_FAULT_MEMORY;
        return 0;
    }
    t->home->heard += n;
    /* For curl, a line that starts like this ends the head, even if there is more in it. */
    if (n > 0 && line[n - 1] == '\n' && (line[0] == '\r' || line[0] == '\n')) {
        if (is_interim(t)) bc_buffer_reset(&t->head);
        else t->head_done = true;
    }
    return n;
}

static size_t on_body(char *bytes, size_t size, size_t count, void *user) {
    bc_transfer *t = user;
    size_t n = size * count;
    t->home->heard += n;
    /* If it paused again, libcurl 7.80 would never free what it holds back. */
    if (t->closing) return n;
    if (t->body.len - t->body.at >= t->high_water) {
        t->paused = true;
        return CURL_WRITEFUNC_PAUSE;
    }
    if (!bc_buffer_add(&t->body, bytes, n)) {
        t->fault = BC_FAULT_MEMORY;
        return 0;
    }
    size_t waiting = t->body.len - t->body.at;
    if (waiting > t->peak) t->peak = waiting;
    return n;
}

/* Comes before every lookup, even that of an address. */
static int on_lookup(void *resolver, void *reserved, void *user) {
    (void)resolver;
    (void)reserved;
    ((bc_transfer *)user)->looking_up = true;
    return 0;
}

/* Notes that the request is kept from going out. curl's message about that would only hide what came before. */
static void stop(bc_transfer *t) {
    t->stopped = true;
    curl_easy_setopt(t->easy, CURLOPT_ERRORBUFFER, (char *)NULL);
}

static int on_connected(void *user, char *remote_ip, char *local_ip, int remote_port, int local_port) {
    bc_transfer *t = user;
    /* With a SOCKS proxy, the lookup of a server's address comes after the dial. */
    t->looking_up = false;
    if (!bc_transfer_may_go_out(t)) return CURL_PREREQFUNC_ABORT;
    t->sent = true;
    /* It can be there from another address of the server. */
    t->fault = BC_FAULT_NONE;
    t->refused[0] = '\0';
    snprintf(t->ends, sizeof t->ends, "%s %d %s %d", local_ip, local_port, remote_ip, remote_port);
    bc_socket_up(t->home, t, local_ip, local_port, remote_ip, remote_port);
    bc_tls_meet(t);
    /* A server that has hung up on a new connection may have answered already. */
    if (!t->dialled && bc_engine_hung_up(t->home, t->ends)) {
        stop(t);
        /* Or curl would take the same connection for the next request. */
        curl_easy_setopt(t->easy, CURLOPT_FORBID_REUSE, 1L);
        return CURL_PREREQFUNC_ABORT;
    }
    /* A TLS library that gets stuck in the middle of a write has sent a part of it, but curl hears of the write only when it is done. If the connection breaks first, not a word of it is in the log. */
    if (t->veiled) t->written = true;
    return CURL_PREREQFUNC_OK;
}

/* How many messages of TLS that carry no data may come for a transfer in one call into curl. An honest server sends a handful. TLS libraries go on for as long as there are more, without a word to curl. */
#define MESSAGES_MAX 1000

/* `m` is a part of what TLS has received. */
static void on_tls_message(bc_transfer *t, const uint8_t *m, size_t n) {
    /* Data comes with the header of its record, and since TLS 1.3 with a byte for its type. */
    if (n < 2 || (n == 5 && m[1] == 3)) return;
    if (t->told_in != t->home->calls) t->messages = 0;
    t->told_in = t->home->calls;
    if (++t->messages == MESSAGES_MAX) bc_socket_cut(t->home, t);
}

/* The log is where every release says what it has written. CURLINFO_REQUEST_SIZE stays 0 in 8.7.1. */
static int on_log(CURL *easy, curl_infotype type, char *text, size_t n, void *user) {
    static const char refused[] = "REFUSED_STREAM";
    bc_transfer *t = user;
    (void)easy;
    /* What goes out while a connection is being made is for a proxy. */
    if ((type == CURLINFO_HEADER_OUT || type == CURLINFO_DATA_OUT) && t->sent) t->written = true;
    /* The server has promised that it did not look at the request, and curl is about to send it again. */
    if (type == CURLINFO_TEXT && n >= sizeof refused - 1 && !memcmp(text, refused, sizeof refused - 1)) {
        t->written = false;
        t->sent = false;
        t->ends[0] = '\0';
        t->home->refused = true;
    }
    if (type == CURLINFO_SSL_DATA_IN) on_tls_message(t, (const uint8_t *)text, n);
    return 0;
}

/* bc_tls_meet switches it on. Comes for the last time when the transfer is over and curl has yet to close the connection. */
static int on_progress(void *user, curl_off_t all, curl_off_t got, curl_off_t rest, curl_off_t sent) {
    (void)all;
    (void)got;
    (void)rest;
    (void)sent;
    bc_tls_part(user);
    return 0;
}

bool bc_transfer_may_go_out(bc_transfer *t) {
    if (!t->closing && !(t->once && t->written)) return true;
    stop(t);
    return false;
}

bc_transfer *blood_curl_transfer_new(size_t high_water, size_t head_max) {
    bc_transfer *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->high_water = high_water;
    t->head_left = head_max;
    t->easy = curl_easy_init();
    /* Without NOSIGNAL, curl changes for the time of each call what SIGPIPE does to the whole process, and one that has no threads for its lookups ends them with SIGALRM. */
    if (!t->easy || curl_easy_setopt(t->easy, CURLOPT_PRIVATE, (void *)t) || curl_easy_setopt(t->easy, CURLOPT_ERRORBUFFER, t->error) ||
        curl_easy_setopt(t->easy, CURLOPT_NOSIGNAL, 1L) || curl_easy_setopt(t->easy, CURLOPT_HEADERFUNCTION, on_head) ||
        curl_easy_setopt(t->easy, CURLOPT_HEADERDATA, t) || curl_easy_setopt(t->easy, CURLOPT_WRITEFUNCTION, on_body) ||
        curl_easy_setopt(t->easy, CURLOPT_WRITEDATA, t) || curl_easy_setopt(t->easy, CURLOPT_RESOLVER_START_FUNCTION, on_lookup) ||
        curl_easy_setopt(t->easy, CURLOPT_RESOLVER_START_DATA, t) || curl_easy_setopt(t->easy, CURLOPT_PREREQFUNCTION, on_connected) ||
        curl_easy_setopt(t->easy, CURLOPT_PREREQDATA, t) || curl_easy_setopt(t->easy, CURLOPT_OPENSOCKETFUNCTION, bc_dial) ||
        curl_easy_setopt(t->easy, CURLOPT_OPENSOCKETDATA, t) || curl_easy_setopt(t->easy, CURLOPT_DEBUGFUNCTION, on_log) ||
        curl_easy_setopt(t->easy, CURLOPT_DEBUGDATA, t) || curl_easy_setopt(t->easy, CURLOPT_VERBOSE, 1L) ||
        curl_easy_setopt(t->easy, CURLOPT_XFERINFOFUNCTION, on_progress) || curl_easy_setopt(t->easy, CURLOPT_XFERINFODATA, t)) {
        blood_curl_transfer_free(t);
        return NULL;
    }
    /* Releases before 7.87 do not have this option. */
    t->waits = blood_curl_transfer_set_number(t, "QUICK_EXIT", 1) != CURLE_OK;
    return t;
}

void blood_curl_transfer_free(bc_transfer *t) {
    t->closing = true;
    if (t->waits && t->looking_up && !t->done && t->home) {
        /* Its own limit would make curl wait in the middle of a turn. */
        curl_easy_setopt(t->easy, CURLOPT_CONNECTTIMEOUT_MS, (long)INT_MAX);
        t->next = t->home->left;
        t->home->left = t;
    } else {
        bc_transfer_end(t);
    }
}

void bc_transfer_end(bc_transfer *t) {
    bc_engine *e = t->home;
    bc_call c;
    bc_call_enter(&c, e);
    /* What curl holds back for a paused transfer is never freed by libcurl 7.80 if others are using the connection, so curl has to get rid of it first. */
    if (t->paused) curl_easy_pause(t->easy, CURLPAUSE_CONT);
    if (e) curl_multi_remove_handle(e->multi, t->easy);
    curl_easy_cleanup(t->easy);
    bc_call_leave(&c);
    if (e) bc_socket_forget(e, t);
    /* By hand, for the case that curl does not use our allocator. */
    for (struct curl_slist *h = t->headers; h; h = h->next) bc_wipe(h->data, strlen(h->data));
    curl_slist_free_all(t->headers);
    bc_wipe_free(t->upload, t->upload_len);
    bc_buffer_free(&t->head);
    bc_buffer_free(&t->body);
    /* The message in it can quote a proxy's password. */
    bc_wipe_free(t, sizeof *t);
}

CURLcode blood_curl_transfer_set_number(bc_transfer *t, const char *name, int64_t value) {
    const struct curl_easyoption *o = curl_easy_option_by_name(name);
    if (!o) return CURLE_UNKNOWN_OPTION;
    switch (o->type) {
    case CURLOT_LONG:
    case CURLOT_VALUES:
        return curl_easy_setopt(t->easy, o->id, (long)value);
    case CURLOT_OFF_T:
        return curl_easy_setopt(t->easy, o->id, (curl_off_t)value);
    default:
        return CURLE_BAD_FUNCTION_ARGUMENT;
    }
}

CURLcode blood_curl_transfer_set_text(bc_transfer *t, const char *name, const uint8_t *text, size_t n) {
    const struct curl_easyoption *o = curl_easy_option_by_name(name);
    if (!o) return CURLE_UNKNOWN_OPTION;
    if (o->type != CURLOT_STRING) return CURLE_BAD_FUNCTION_ARGUMENT;
    char *copy;
    CURLcode rc = bc_text_copy(text, n, &copy);
    if (rc) return rc;
    rc = curl_easy_setopt(t->easy, o->id, copy);
    bc_wipe_free(copy, n);
    return rc;
}

CURLcode blood_curl_transfer_unset(bc_transfer *t, const char *name) {
    const struct curl_easyoption *o = curl_easy_option_by_name(name);
    if (!o) return CURLE_UNKNOWN_OPTION;
    if (o->type != CURLOT_STRING) return CURLE_BAD_FUNCTION_ARGUMENT;
    return curl_easy_setopt(t->easy, o->id, (char *)NULL);
}

CURLcode blood_curl_transfer_add_header(bc_transfer *t, const uint8_t *line, size_t n) {
    char *copy;
    CURLcode rc = bc_text_copy(line, n, &copy);
    if (rc) return rc;
    struct curl_slist *longer = curl_slist_append(t->headers, copy);
    bc_wipe_free(copy, n);
    if (!longer) return CURLE_OUT_OF_MEMORY;
    t->headers = longer;
    return CURLE_OK;
}

CURLcode blood_curl_transfer_set_upload(bc_transfer *t, const uint8_t *bytes, size_t n) {
    /* curl reads the body from here for as long as it is sending, which can be long after the caller's own copy is gone. */
    uint8_t *copy = malloc(n > 0 ? n : 1);
    if (!copy) return CURLE_OUT_OF_MEMORY;
    if (n > 0) memcpy(copy, bytes, n);
    bc_wipe_free(t->upload, t->upload_len);
    t->upload = copy;
    t->upload_len = n;
    CURLcode rc = curl_easy_setopt(t->easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)n);
    return rc ? rc : curl_easy_setopt(t->easy, CURLOPT_POSTFIELDS, (char *)copy);
}

void blood_curl_transfer_send_once(bc_transfer *t, bool tls) {
    t->once = true;
    t->veiled = tls;
}

CURLMcode blood_curl_transfer_start(bc_transfer *t, bc_engine *e) {
    if (!bc_watch_start() || curl_easy_setopt(t->easy, CURLOPT_HTTPHEADER, t->headers) || curl_easy_setopt(t->easy, CURLOPT_CLOSESOCKETFUNCTION, bc_socket_close) ||
        curl_easy_setopt(t->easy, CURLOPT_CLOSESOCKETDATA, e)) return CURLM_OUT_OF_MEMORY;
    CURLMcode rc = curl_multi_add_handle(e->multi, t->easy);
    if (rc == CURLM_OK) t->home = e;
    return rc;
}

void bc_transfer_finish(bc_transfer *t, CURLcode code) {
    long proxy = 0;
    curl_socket_t kept = CURL_SOCKET_BAD;
    curl_easy_getinfo(t->easy, CURLINFO_SSL_VERIFYRESULT, &t->verify);
    curl_easy_getinfo(t->easy, CURLINFO_PROXY_SSL_VERIFYRESULT, &proxy);
    curl_easy_getinfo(t->easy, CURLINFO_ACTIVESOCKET, &kept);
    /* 1 is a certificate that nobody looked at. A proxy that fails the check keeps us from the server's. */
    if (t->verify <= 1 && proxy > 1) t->verify = proxy;
    t->code = t->stopped ? CURLE_GOT_NOTHING : code;
    if (bc_socket_was_cut(t->home, t)) {
        t->fault = BC_FAULT_FLOOD;
        /* An answer that ends with its connection would seem complete. */
        if (!t->code) t->code = CURLE_RECV_ERROR;
    }
    t->kept = kept != CURL_SOCKET_BAD;
    t->reused = !t->dialled;
    t->done = true;
    bc_trust_reveal(t);
}

void blood_curl_transfer_look(const bc_transfer *t, bc_progress *out) {
    *out = (bc_progress){
        .waiting = t->body.len - t->body.at,
        .peak = t->peak,
        .head_len = t->head.len,
        .verify = t->verify,
        .code = t->code,
        .sent = t->sent,
        .head = t->head_done,
        .done = t->done,
        .kept = t->kept,
        .reused = t->reused,
        .fault = t->fault,
        .written = t->written,
        .shares = t->shares,
        .torn = t->torn,
    };
}

size_t blood_curl_transfer_take_head(bc_transfer *t, uint8_t *out, size_t cap) {
    size_t n = bc_buffer_take(&t->head, out, cap);
    bc_buffer_free(&t->head);
    return n;
}

size_t blood_curl_transfer_read(bc_transfer *t, uint8_t *out, size_t cap) {
    size_t n = bc_buffer_take(&t->body, out, cap);
    if (t->paused && t->body.len == 0 && !t->done) {
        t->paused = false;
        bc_call c;
        /* curl has nghttp2 write here if that holds anything back, although it had nothing in the releases that we have seen. */
        bc_call_enter(&c, t->home);
        /* curl hands over what it held back before this returns, so on_body can run and pause again. */
        CURLcode rc = curl_easy_pause(t->easy, CURLPAUSE_CONT);
        bc_call_leave(&c);
        if (rc) bc_transfer_finish(t, rc);
    }
    return n;
}

const char *blood_curl_transfer_error(const bc_transfer *t) { return t->error[0] ? t->error : curl_easy_strerror(t->code); }

const char *blood_curl_option_error(CURLcode code) { return curl_easy_strerror(code); }
