// The C library's side of `make test-host`, and main(). See host.h.

#include "host.h"

#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CASE_TIMEOUT_S 60
#define MAX_JOBS       16
#define MAX_REPORTS    5 // failed cases to show before giving up

// A mounted filesystem can't be unmounted, so leaks can't be told apart.
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_leaks=0:handle_abort=1:detect_stack_use_after_return=1"; }
const char *__ubsan_default_options(void);
const char *__ubsan_default_options(void) { return "print_stacktrace=1"; }

// ---------------------------------------------------------------------------
// Output and failures
// ---------------------------------------------------------------------------

static char console[8192]; // the last of what the kernel printed
static size_t console_len;

void host_putc(char c) { console[console_len++ % sizeof console] = c; }

void host_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

static void show_console(void) {
    if (console_len == 0) return;
    size_t n = console_len < sizeof console ? console_len : sizeof console;
    fprintf(stderr, "--- the kernel's last output:\n");
    for (size_t i = console_len - n; i < console_len; i++) fputc(console[i % sizeof console], stderr);
    fprintf(stderr, "\n---\n");
}

void host_fail(const char *file, int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s:%d: ", file, line);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    show_console();
    abort();
}

void host_panicked(void) {
    show_console();
    abort();
}

// ---------------------------------------------------------------------------
// Memory and files
// ---------------------------------------------------------------------------

void *host_alloc(size_t size) {
    void *p = malloc(size);
    CHECK(p, "out of memory (%zu bytes)", size);
    return p;
}

void *host_alloc_page(void) {
    void *p = aligned_alloc(4096, 4096);
    CHECK(p, "out of memory (a page)");
    return p;
}

void *host_realloc(void *p, size_t size) {
    p = realloc(p, size);
    CHECK(p, "out of memory (%zu bytes)", size);
    return p;
}

void host_free(void *p) { free(p); }

uint8_t *host_read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    CHECK(f, "%s: %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    *size = (size_t)ftell(f);
    rewind(f);
    uint8_t *data = host_alloc(*size);
    CHECK(fread(data, 1, *size, f) == *size, "%s: could not read it", path);
    fclose(f);
    return data;
}

void host_write_file(const char *path, const void *data, size_t size) {
    FILE *f = fopen(path, "wb");
    CHECK(f, "%s: %s", path, strerror(errno));
    bool ok = size == 0 || fwrite(data, 1, size, f) == size;
    CHECK(fclose(f) == 0 && ok, "%s: could not write it", path);
}

void host_mkdir(const char *path) { CHECK(mkdir(path, 0777) == 0, "mkdir %s: %s", path, strerror(errno)); }

// ---------------------------------------------------------------------------
// Running things
// ---------------------------------------------------------------------------

static jmp_buf escape;

void host_run(void (*fn)(void *), void *arg) {
    if (setjmp(escape) == 0) fn(arg);
}

void host_escape(void) { longjmp(escape, 1); }

static const char *self;     // argv[0]
static char test_args[1024]; // the test and its image, to repeat it with

bool host_cases(const char *what, unsigned first, unsigned count, void (*fn)(uint64_t number)) {
    struct {
        pid_t pid;
        unsigned number;
    } jobs[MAX_JOBS] = {0};
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    unsigned max = cpus < 1 ? 1 : cpus > MAX_JOBS ? MAX_JOBS : (unsigned)cpus;
    unsigned next = 0, running = 0, failed = 0;
    while (running || (next < count && failed < MAX_REPORTS)) {
        if (next < count && running < max && failed < MAX_REPORTS) {
            unsigned number = first + next++, slot = 0;
            while (jobs[slot].pid) slot++;
            fflush(NULL);
            pid_t pid = fork();
            CHECK(pid >= 0, "fork: %s", strerror(errno));
            if (pid == 0) {
                alarm(CASE_TIMEOUT_S);
                fn(number);
                _exit(0);
            }
            jobs[slot].pid = pid;
            jobs[slot].number = number;
            running++;
            continue;
        }
        int status;
        pid_t pid = wait(&status);
        CHECK(pid > 0, "wait: %s", strerror(errno));
        unsigned slot = 0;
        while (jobs[slot].pid != pid) slot++;
        jobs[slot].pid = 0;
        running--;
        if (status == 0) continue;
        failed++;
        bool hung = WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM;
        fprintf(stderr, "FAILED: %s, case %u%s. To repeat it: %s %s %u 1\n", what, jobs[slot].number,
                hung ? " (it hung)" : "", self, test_args, jobs[slot].number);
    }
    if (failed) return false;
    host_printf("  %s: %u cases ok\n", what, count);
    return true;
}

static const char *usage_text =
    "usage: test-host fat-seed <image>                      put a few files on a FAT volume\n"
    "       test-host fat-stress <image> full|root|mixed <dir>  change files, and write what must be there to <dir>\n"
    "       test-host fat-tree <image> <dir>                copy everything on the volume to <dir>\n"
    "       test-host fat-damaged <image> [first [count]]\n"
    "       test-host partitions|initramfs|elf|net [first [count]]\n";

int main(int argc, char **argv) {
    self = argv[0];
    const char *test = argc > 1 ? argv[1] : "";
    bool damaged_fat = strcmp(test, "fat-damaged") == 0;
    if (strcmp(test, "fat-seed") == 0 && argc == 3) return !test_fat_seed(argv[2]);
    if (strcmp(test, "fat-stress") == 0 && argc == 5) return !test_fat_stress(argv[2], argv[3], argv[4]);
    if (strcmp(test, "fat-tree") == 0 && argc == 4) return !test_fat_tree(argv[2], argv[3]);
    if (damaged_fat && argc < 3) test = "";
    int at = damaged_fat ? 3 : 2;
    unsigned first = argc > at ? (unsigned)strtoul(argv[at], NULL, 10) : 0;
    unsigned count = argc > at + 1 ? (unsigned)strtoul(argv[at + 1], NULL, 10) : 0; // 0: the test's own choice
    snprintf(test_args, sizeof test_args, "%s%s%s", test, damaged_fat ? " " : "", damaged_fat ? argv[2] : "");
    if (strcmp(test, "fat-damaged") == 0) return !test_fat_damaged(argv[2], first, count ? count : 1500);
    if (strcmp(test, "partitions") == 0) return !test_partitions(first, count ? count : 3000);
    if (strcmp(test, "initramfs") == 0) return !test_initramfs(first, count ? count : 3000);
    if (strcmp(test, "elf") == 0) return !test_elf(first, count ? count : 3000);
    if (strcmp(test, "net") == 0) return !test_net(first, count ? count : 3000);
    fputs(usage_text, stderr);
    return 2;
}
