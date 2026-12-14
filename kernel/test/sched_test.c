// The scheduler (sched.c): threads that never yield all get CPU time,
// spread over the CPUs, and a sleeping thread sleeps as long as it asked.

#include <kheap.h>
#include <kprintf.h>
#include <ktest.h>
#include <sched.h>
#include <smp.h>
#include <time.h>

#define TEST_SPINNERS   4
#define TEST_SPIN_MS    200
#define TEST_SLEEP_MS   50
#define TEST_TIMEOUT_MS 5000

static volatile int last_spinner;
static volatile uint64_t stints[TEST_SPINNERS]; // times each spinner got the CPU back from another one
static volatile uint64_t spinner_cpus;          // the CPUs spinners ran on (bit i: cpus[i])
static volatile uint64_t slept_ns;

// Spin for TEST_SPIN_MS without ever yielding or sleeping. Only the timer
// tick can take the CPU away.
static void spinner(void *arg) {
    int me = (int)(uintptr_t)arg;
    uint64_t end = clock_monotonic_ns() + TEST_SPIN_MS * NS_PER_MS;
    while (clock_monotonic_ns() < end) {
        if (last_spinner != me) {
            last_spinner = me;
            stints[me]++;
        }
        uint64_t cpu = 1ull << thread_current()->cpu;
        if (!(spinner_cpus & cpu)) __atomic_or_fetch(&spinner_cpus, cpu, __ATOMIC_RELAXED);
    }
}

static void sleeper(void *arg) {
    uint64_t t0 = clock_monotonic_ns();
    thread_sleep(TEST_SLEEP_MS);
    slept_ns = clock_monotonic_ns() - t0;
}

KTEST(sched_preempts_threads_that_never_yield) {
    size_t threads0 = sched_thread_count();
    uint64_t allocs0 = kheap_get_stats().allocations;
    last_spinner = -1;
    spinner_cpus = 0;
    for (int i = 0; i < TEST_SPINNERS; i++) {
        stints[i] = 0;
        char name[16];
        ksnprintf(name, sizeof name, "spinner%d", i);
        KASSERT(thread_create(name, spinner, (void *)(uintptr_t)i) != NULL);
    }
    KASSERT(ktest_wait_threads(threads0, TEST_TIMEOUT_MS));

    // Each spinner wants the CPU for the whole TEST_SPIN_MS, so with
    // SCHED_QUANTUM_MS slices each must have had it more than once.
    for (int i = 0; i < TEST_SPINNERS; i++)
        if (stints[i] < 2) KFAIL("spinner %d got the CPU only %lu times", i, stints[i]);
    // CPU-bound threads spread over the CPUs (all of them, when there are
    // as many spinners).
    unsigned cpus = smp_cpu_count(), spread = __builtin_popcountll(spinner_cpus);
    if (spread < (cpus < TEST_SPINNERS ? cpus : TEST_SPINNERS))
        KFAIL("%d spinners ran on %u of %u CPUs (%lx)", TEST_SPINNERS, spread, cpus, spinner_cpus);
    KEXPECT_EQ(kheap_get_stats().allocations, allocs0);
}

KTEST(sched_thread_sleep_waits) {
    size_t threads0 = sched_thread_count();
    uint64_t allocs0 = kheap_get_stats().allocations;
    slept_ns = 0;
    KASSERT(thread_create("sleeper", sleeper, NULL) != NULL);
    KASSERT(ktest_wait_threads(threads0, TEST_TIMEOUT_MS));
    if (slept_ns < TEST_SLEEP_MS * NS_PER_MS)
        KFAIL("thread_sleep(%d) returned after %lu us", TEST_SLEEP_MS, slept_ns / 1000);
    KEXPECT_EQ(kheap_get_stats().allocations, allocs0);
}
