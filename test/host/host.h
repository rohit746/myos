#pragma once
// `make test-host`: the kernel code that reads disks, archives, programs and
// packets, compiled for this machine with AddressSanitizer and
// UndefinedBehaviorSanitizer and run as an ordinary program.
//
//   shim.c        the rest of the kernel, as far as that code calls it: the
//                 heap, locks, clock, threads, pages, user memory
//   host.c        files, processes and output from the C library (the only
//                 file here that includes its headers), and main()
//   fat_test.c    FAT volumes: a stress run checked against a model, and
//                 damaged ones
//   image_test.c  damaged partition tables, initramfs archives, ELF files
//   net_test.c    DHCP, ARP, ICMP, UDP and TCP with a peer that damages what
//                 it sends
//
// The damage tests run many cases, each in a process of its own, so every
// one starts with a fresh kernel. What a case does follows from its number,
// so a failure is repeated by running that number again.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Print to stdout. kprintf's output is kept, and only shown by a failure.
__attribute__((format(printf, 1, 2))) void host_printf(const char *fmt, ...);

// Fail: print the message and what the kernel printed last, and abort (the
// sanitizer adds a backtrace).
__attribute__((noreturn, format(printf, 3, 4))) void host_fail(const char *file, int line, const char *fmt, ...);
#define CHECK(cond, ...)                                    \
    do {                                                    \
        if (!(cond)) host_fail(__FILE__, __LINE__, __VA_ARGS__); \
    } while (0)

// panic() has printed its message.
__attribute__((noreturn)) void host_panicked(void);

// One character the kernel printed.
void host_putc(char c);

// The C library's heap; these fail the test when it is out of memory.
void *host_alloc(size_t size);
void *host_alloc_page(void); // 4096 bytes, aligned to that
void *host_realloc(void *p, size_t size);
void host_free(void *p);

uint8_t *host_read_file(const char *path, size_t *size);
void host_write_file(const char *path, const void *data, size_t size);
void host_mkdir(const char *path);

// Run fn(arg) until it returns or calls host_escape().
void host_run(void (*fn)(void *), void *arg);
__attribute__((noreturn)) void host_escape(void);

// Run fn(number) for `count` cases from `first` on, each in a process of its
// own. False if any crashed, failed a CHECK or hung; says which.
bool host_cases(const char *what, unsigned first, unsigned count, void (*fn)(uint64_t number));

// ---------------------------------------------------------------------------
// shim.c
// ---------------------------------------------------------------------------

struct vmm_space;

// The clock only moves when a thread waits, or by this.
void host_advance_ns(uint64_t ns);

// Run what the net thread does when it wakes up, once, and move the clock on
// a little. (Whatever waits for the network does this.)
void host_net_pass(void);

// Forget (and free) the pages mapped in `space`; how many there were.
size_t host_space_free(struct vmm_space *space);

// ---------------------------------------------------------------------------
// Random numbers and damage (image_test.c)
// ---------------------------------------------------------------------------

struct rng {
    uint64_t state;
};

uint64_t rnd(struct rng *r);
// Below `n`; at least 1 in `n`.
static inline uint64_t below(struct rng *r, uint64_t n) { return rnd(r) % n; }
static inline bool one_in(struct rng *r, uint64_t n) { return below(r, n) == 0; }

// Change something in p[0, len): a bit, a byte, or a 16- or 32-bit field to
// a value parsers get wrong.
void damage(struct rng *r, uint8_t *p, size_t len);

// ---------------------------------------------------------------------------
// The tests: false if one failed
// ---------------------------------------------------------------------------

bool test_fat_seed(const char *image);
bool test_fat_stress(const char *image, const char *mode, const char *tree);
bool test_fat_tree(const char *image, const char *tree);
bool test_fat_damaged(const char *image, unsigned first, unsigned count);
bool test_partitions(unsigned first, unsigned count);
bool test_initramfs(unsigned first, unsigned count);
bool test_elf(unsigned first, unsigned count);
bool test_net(unsigned first, unsigned count);
