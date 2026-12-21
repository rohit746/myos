#pragma once
// In-kernel unit tests, run by `make test-kernel`.
//
//   KTEST(crc32_check_value) {
//       KEXPECT_EQ(crc32(0, "123456789", 9), 0xcbf43926);
//   }
//
// Each KTEST goes into the .ktests linker section, so there is no list to
// keep: the kernel built with -DMYOS_KTEST runs every test there at the end
// of boot, once threads run on every CPU and the VFS, the disks and
// processes are up, prints the results to the serial port as TAP, and exits
// QEMU with the outcome (isa-debug-exit). Tests run one at a time, on the
// boot thread; nothing else runs meanwhile but the idle threads and
// interrupt handlers, so a test may count heap allocations and free pages
// before and after. Tests live in kernel/test/, which only that
// build compiles. A KTEST in any other file compiles to nothing without
// MYOS_KTEST, so a normal kernel holds no test code. Undefined behaviour in
// that build (an out-of-range shift, signed overflow, a misaligned pointer)
// ends in an "invalid opcode" crash screen naming the function.
//
// A failed check prints its file:line. KASSERT also ends the test (it
// returns from the function it is in, so use it in the KTEST's own body, or
// in a helper whose caller can carry on); KEXPECT and KEXPECT_EQ let the
// test carry on, and KFAIL fails it with a message. Either way the run goes
// on to the next test.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct limine_memmap_response;
struct pmm_stats;

struct ktest_state {
    bool failed;
};

struct ktest {
    const char *name;
    void (*fn)(struct ktest_state *ktest_state_);
};

// Mark the running test failed and print "file:line: <message>" as a TAP
// diagnostic.
__attribute__((format(printf, 4, 5))) void ktest_fail(struct ktest_state *s, const char *file, int line,
                                                      const char *fmt, ...);

#ifdef MYOS_KTEST
#define KTEST(name)                                                                                    \
    static void ktest_fn_##name(struct ktest_state *ktest_state_);                                    \
    __attribute__((used, section(".ktests"), aligned(8))) static const struct ktest ktest_##name = { \
        #name, ktest_fn_##name};                                                                       \
    static void ktest_fn_##name(struct ktest_state *ktest_state_)
#else
// Never called, so never emitted.
#define KTEST(name) __attribute__((unused)) static inline void ktest_fn_##name(struct ktest_state *ktest_state_)
#endif

#define KEXPECT(cond)                                                                \
    do {                                                                             \
        if (!(cond)) ktest_fail(ktest_state_, __FILE__, __LINE__, "KEXPECT(%s) failed", #cond); \
    } while (0)

#define KFAIL(...) ktest_fail(ktest_state_, __FILE__, __LINE__, __VA_ARGS__)

#define KASSERT(cond)                                                                \
    do {                                                                             \
        if (!(cond)) {                                                               \
            ktest_fail(ktest_state_, __FILE__, __LINE__, "KASSERT(%s) failed", #cond); \
            return;                                                                  \
        }                                                                            \
    } while (0)

// Compares integers or pointers, each evaluated once.
#define KEXPECT_EQ(a, b)                                                                                 \
    do {                                                                                                 \
        int64_t ktest_a_ = (int64_t)(a), ktest_b_ = (int64_t)(b);                                        \
        if (ktest_a_ != ktest_b_)                                                                        \
            ktest_fail(ktest_state_, __FILE__, __LINE__, "KEXPECT_EQ(%s, %s) failed: %ld (0x%lx) != %ld (0x%lx)", \
                       #a, #b, ktest_a_, (uint64_t)ktest_a_, ktest_b_, (uint64_t)ktest_b_);              \
    } while (0)

// What boot saw, for the tests (main.c sets these): the bootloader's memory
// map, the PMM's counts right after pmm_init(), and where the kernel image
// is (physical and virtual).
extern struct limine_memmap_response *ktest_memmap;
extern struct pmm_stats ktest_pmm_at_init;
extern uint64_t ktest_kernel_phys, ktest_kernel_virt;

// Wait until no more than `count` threads are left (sched_thread_count()),
// sleeping meanwhile: for a test's threads to exit and be freed. False if
// there are still more after `timeout_ms`.
bool ktest_wait_threads(size_t count, uint64_t timeout_ms);

// Run every KTEST, print TAP to the serial port, then exit QEMU: status 1 if
// all passed, 3 if any failed (isa-debug-exit turns the value v written to
// its port into (v << 1) | 1). Halts if there is no such device.
__attribute__((noreturn)) void ktest_run_all(void);
