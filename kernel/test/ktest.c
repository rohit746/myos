// The KTEST runner (ktest.h). Only built by `make test-kernel`.

#include <cpu.h>
#include <kprintf.h>
#include <ktest.h>
#include <pmm.h>
#include <sched.h>
#include <stdarg.h>
#include <stddef.h>
#include <time.h>

// QEMU's isa-debug-exit device (scripts/ktest.sh gives QEMU one).
#define DEBUG_EXIT_PORT 0xf4

// Every KTEST, placed between these by the linker script.
extern const struct ktest ktests_start[], ktests_end[];

struct limine_memmap_response *ktest_memmap;
struct pmm_stats ktest_pmm_at_init;
uint64_t ktest_kernel_phys, ktest_kernel_virt;

bool ktest_wait_threads(size_t count, uint64_t timeout_ms) {
    uint64_t t0 = clock_monotonic_ns();
    while (sched_thread_count() > count) {
        if (clock_monotonic_ns() - t0 > timeout_ms * NS_PER_MS) return false;
        thread_sleep(5);
    }
    return true;
}

void ktest_fail(struct ktest_state *s, const char *file, int line, const char *fmt, ...) {
    s->failed = true;
    kprintf("#   %s:%d: ", file, line);
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
    kprintf("\n");
}

void ktest_run_all(void) {
    size_t count = (size_t)(ktests_end - ktests_start), failed = 0;
    kprintf("\nTAP version 13\n1..%zu\n", count);
    for (size_t i = 0; i < count; i++) {
        const struct ktest *t = &ktests_start[i];
        struct ktest_state s = {.failed = false};
        t->fn(&s);
        if (s.failed) failed++;
        kprintf("%s %zu - %s\n", s.failed ? "not ok" : "ok", i + 1, t->name);
    }
    kprintf("# %zu passed, %zu failed\n", count - failed, failed);
    // QEMU exits soon after (not always before the next instruction). On a
    // machine without the device, this just halts.
    outb(DEBUG_EXIT_PORT, failed ? 1 : 0);
    halt_forever();
}
