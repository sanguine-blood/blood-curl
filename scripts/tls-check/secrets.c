/* Loaded into the test client to look for a secret in all memory that is freed. The client leaves one block with it behind on purpose, which shows that the search works. */
#define _GNU_SOURCE
#include <execinfo.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#define usable_size malloc_size
#else
#include <malloc.h>
#define usable_size malloc_usable_size
#endif

#define LENGTH 10
static atomic_long blocks, found;
static _Thread_local bool busy;

/* The function that called the one with this frame, and so on up. Blood's code has frame pointers but no unwind tables. */
static void print_callers(void **frame) {
    void *callers[24];
    int n = 0;
    while (frame && n < 24) {
        callers[n++] = frame[1];
        void **up = frame[0];
        if (up <= frame || up > frame + 100000) break;
        frame = up;
    }
    backtrace_symbols_fd(callers, n, STDERR_FILENO);
}

static void look(void *p, bool goes) {
    if (!p || busy) return;
    busy = true;
    blocks++;
    /* Spelled out here and cleared again, so that it stands nowhere by itself. `b64` is Base64("SECRETMAR"), which appears in every Base64 encoding of 3+ copies of SECRETMARK regardless of alignment. */
    volatile char secret[LENGTH], lower[LENGTH], b64[12];
    for (int i = 0; i < LENGTH; i++) {
        secret[i] = "TFDSFUNBSL"[i] - 1;
        lower[i] = secret[i] | 32;
    }
    for (int i = 0; i < 12; i++) b64[i] = "V1WEVlWVUVGT"[i] - 1;
    size_t n = usable_size(p);
    if (memmem(p, n, (const char *)secret, LENGTH) || memmem(p, n, (const char *)lower, LENGTH) || memmem(p, n, (const char *)b64, 12)) {
        if (++found > 1 && found < 5) {
            fprintf(stderr, "a secret in %zu bytes, freed here (names need --dev, and llvm-symbolizer on Linux):\n", n);
            print_callers(__builtin_frame_address(0));
        }
        /* Whoever gets this memory next would seem to have left it there. */
        if (goes) memset(p, 0, n);
    }
    for (int i = 0; i < LENGTH; i++) secret[i] = lower[i] = 0;
    for (int i = 0; i < 12; i++) b64[i] = 0;
    busy = false;
}

__attribute__((destructor)) static void tell(void) {
    bool right = found == 1;
    printf("%s  no secret in %ld freed blocks, except for the one left on purpose%s\n", right ? "ok  " : "FAIL", blocks, right ? "" : found ? ": found more" : ": found none");
    fflush(stdout);
    if (!right) _exit(1);
}

#ifdef __APPLE__

static void seen_free(void *p) {
    look(p, true);
    free(p);
}

static void *seen_realloc(void *p, size_t n) {
    if (p && (n == 0 || n != usable_size(p))) look(p, n == 0);
    return realloc(p, n);
}

__attribute__((used, section("__DATA,__interpose"))) static struct {
    const void *ours, *theirs;
} replace[] = {{(const void *)seen_free, (const void *)free}, {(const void *)seen_realloc, (const void *)realloc}};

#else

void __libc_free(void *p);
void *__libc_realloc(void *p, size_t n);

void free(void *p) {
    look(p, true);
    __libc_free(p);
}

void *realloc(void *p, size_t n) {
    if (p && (n == 0 || n != usable_size(p))) look(p, n == 0);
    return __libc_realloc(p, n);
}

#endif
