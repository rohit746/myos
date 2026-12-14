// TLB shootdowns (smp.c): a kernel page is remapped while threads on every
// CPU read it, and no CPU may read the old page afterwards.

#include <arch.h>
#include <cpu.h>
#include <kheap.h>
#include <ktest.h>
#include <memory.h>
#include <pmm.h>
#include <sched.h>
#include <smp.h>
#include <time.h>
#include <vmm.h>

#define TEST_VIRT       (VMM_MMIO_BASE + VMM_MMIO_SIZE) // nothing else maps there
#define TEST_OLD        0x01d01d01d01d01d0ull
#define TEST_NEW        0x0e30e30e30e30e30ull
#define TEST_TIMEOUT_MS 5000

enum { PHASE_OLD, PHASE_REMAP, PHASE_NEW, PHASE_DONE };

static volatile int phase;
static volatile unsigned inside;
static volatile uint64_t cpus_old, cpus_new; // CPUs that read the old page, the new one
static volatile uint64_t reads, stale, garbage;

// Keep reading the test page. While the page is remapped (PHASE_REMAP) no
// reader may be in the middle of a read: `inside` counts the ones that are.
static void reader(void *arg) {
    for (;;) {
        if (__atomic_load_n(&phase, __ATOMIC_SEQ_CST) == PHASE_REMAP) {
            pause();
            continue;
        }
        __atomic_add_fetch(&inside, 1, __ATOMIC_SEQ_CST);
        int ph = __atomic_load_n(&phase, __ATOMIC_SEQ_CST);
        if (ph == PHASE_OLD || ph == PHASE_NEW) {
            preempt_disable(); // so the CPU it reads on is the one noted
            uint64_t v = *(volatile uint64_t *)TEST_VIRT;
            uint64_t bit = 1ull << this_cpu()->index;
            preempt_enable();
            if (ph == PHASE_OLD) {
                if (v != TEST_OLD) __atomic_add_fetch(&garbage, 1, __ATOMIC_RELAXED);
                else if (!(cpus_old & bit)) __atomic_or_fetch(&cpus_old, bit, __ATOMIC_RELAXED);
            } else if (v == TEST_OLD) {
                __atomic_add_fetch(&stale, 1, __ATOMIC_RELAXED); // a translation the shootdown missed
            } else if (v != TEST_NEW) {
                __atomic_add_fetch(&garbage, 1, __ATOMIC_RELAXED);
            } else if (!(cpus_new & bit)) {
                __atomic_or_fetch(&cpus_new, bit, __ATOMIC_RELAXED);
            }
            __atomic_add_fetch(&reads, 1, __ATOMIC_RELAXED);
        }
        __atomic_sub_fetch(&inside, 1, __ATOMIC_SEQ_CST);
        if (ph == PHASE_DONE) break;
    }
}

static bool wait_until(volatile uint64_t *mask, uint64_t want) {
    uint64_t t0 = clock_monotonic_ns();
    while ((*mask & want) != want) {
        if (clock_monotonic_ns() - t0 > TEST_TIMEOUT_MS * NS_PER_MS) return false;
        thread_sleep(1);
    }
    return true;
}

KTEST(tlb_shootdown_reaches_every_cpu) {
    size_t threads0 = sched_thread_count();
    uint64_t allocs0 = kheap_get_stats().allocations, phys;
    KASSERT(!vmm_virt_to_phys(&kernel_space, TEST_VIRT, &phys));
    uint64_t old_page = pmm_alloc_page(), new_page = pmm_alloc_page();
    KASSERT(old_page != 0 && new_page != 0);
    *(uint64_t *)phys_to_virt(old_page) = TEST_OLD;
    *(uint64_t *)phys_to_virt(new_page) = TEST_NEW;
    KASSERT(vmm_map(&kernel_space, TEST_VIRT, old_page, VMM_WRITE));

    phase = PHASE_OLD;
    inside = 0;
    cpus_old = cpus_new = reads = stale = garbage = 0;
    uint64_t online = smp_online_mask();
    unsigned n = 2 * smp_cpu_count(); // more than there are CPUs, so they all keep reading
    unsigned started = 0;
    for (; started < n; started++)
        if (thread_create("tlb reader", reader, NULL) == NULL) break;
    KEXPECT_EQ(started, n);

    // Every CPU has read the old page, and has it in its TLB...
    if (!wait_until(&cpus_old, online)) KFAIL("after %d ms only CPUs %lx of %lx read the old page", TEST_TIMEOUT_MS,
                                              cpus_old, online);
    __atomic_store_n(&phase, PHASE_REMAP, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&inside, __ATOMIC_SEQ_CST)) thread_yield();
    // ...and after the remap, every CPU must read the new one.
    vmm_unmap(&kernel_space, TEST_VIRT);
    bool mapped = vmm_map(&kernel_space, TEST_VIRT, new_page, VMM_WRITE);
    KEXPECT(mapped);
    if (mapped) __atomic_store_n(&phase, PHASE_NEW, __ATOMIC_SEQ_CST);
    if (mapped && !wait_until(&cpus_new, online))
        KFAIL("after %d ms only CPUs %lx of %lx read the new page (%lu stale reads of the old one)", TEST_TIMEOUT_MS,
              cpus_new, online, stale);

    __atomic_store_n(&phase, PHASE_DONE, __ATOMIC_SEQ_CST);
    KEXPECT(ktest_wait_threads(threads0, TEST_TIMEOUT_MS));
    if (mapped) vmm_unmap(&kernel_space, TEST_VIRT);
    pmm_free_page(old_page);
    pmm_free_page(new_page);

    if (stale || garbage) KFAIL("after the remap, %lu of %lu reads saw the old page (%lu saw neither)", stale, reads, garbage);
    KEXPECT_EQ(kheap_get_stats().allocations, allocs0);
}
