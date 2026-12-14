// The kernel heap (kheap.c): edge cases, alignment, large blocks, krealloc,
// and a long random sequence of mixed-size allocations with content checks.
// Each test leaves the heap as it found it: no allocation left over, and
// every page it took from the PMM back or accounted for.

#include <kheap.h>
#include <ktest.h>
#include <memory.h>
#include <pmm.h>
#include <vmm.h>

#define STRESS_SLOTS 512
#define STRESS_OPS   30000

static uint64_t rng_state = 0x243f6a8885a308d3ull;
static uint64_t rng(void) { // xorshift64*
    rng_state ^= rng_state >> 12;
    rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return rng_state * 0x2545f4914f6cdd1dull;
}

static inline uint8_t fill_byte(uint64_t seed, size_t i) { return (uint8_t)(seed + i * 131 + (i >> 9)); }

static void fill(void *p, size_t n, uint64_t seed) {
    uint8_t *b = p;
    for (size_t i = 0; i < n; i++) b[i] = fill_byte(seed, i);
}

// Whether `n` bytes at `p` hold fill(p, n, seed)'s pattern.
static bool filled(const void *p, size_t n, uint64_t seed) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        if (b[i] != fill_byte(seed, i)) return false;
    return true;
}

static bool all(const uint8_t *p, size_t n, uint8_t value) {
    for (size_t i = 0; i < n; i++)
        if (p[i] != value) return false;
    return true;
}

// The heap has as many live allocations as at `h0`, and its blocks check out.
static void expect_no_leaks(struct ktest_state *ktest_state_, const struct kheap_stats *h0) {
    kheap_check();
    struct kheap_stats h = kheap_get_stats();
    KEXPECT_EQ(h.allocations, h0->allocations);
    KEXPECT_EQ(h.used_bytes, h0->used_bytes);
}

KTEST(kheap_edge_cases) {
    struct kheap_stats h0 = kheap_get_stats();
    KEXPECT_EQ(kmalloc(0), NULL);
    kfree(NULL);
    KEXPECT_EQ(kmalloc(KHEAP_MAX_SIZE + 1), NULL);
    KEXPECT_EQ(kcalloc(SIZE_MAX / 2, 4), NULL); // the multiplication overflows
    uint8_t *z = kcalloc(100, 7);
    KASSERT(z != NULL);
    KEXPECT_EQ((uintptr_t)z % 16, 0);
    KEXPECT(all(z, 700, 0));
    uint8_t *one = kmalloc(1);
    KASSERT(one != NULL);
    KEXPECT_EQ((uintptr_t)one % 16, 0);
    KEXPECT_EQ(one[0], KHEAP_POISON); // new memory isn't zeroed
    kfree(one);
    kfree(z);
    expect_no_leaks(ktest_state_, &h0);
}

KTEST(kheap_alignment) {
    struct kheap_stats h0 = kheap_get_stats();
    static const size_t aligns[] = {16, 64, 256, 4096, 65536, 2 << 20};
    enum { N = sizeof aligns / sizeof aligns[0] };
    void *al[N];
    for (size_t i = 0; i < N; i++) {
        size_t n = 4096 + i * 100;
        al[i] = kmalloc_aligned(n, aligns[i]);
        if (al[i] == NULL || (uintptr_t)al[i] % aligns[i])
            KFAIL("kmalloc_aligned(%lu, %lu) returned %p", (uint64_t)n, (uint64_t)aligns[i], al[i]);
        if (al[i]) fill(al[i], n, i);
    }
    for (size_t i = 0; i < N; i++)
        if (al[i] && !filled(al[i], 4096 + i * 100, i)) KFAIL("aligned block %lu was overwritten", (uint64_t)i);
    for (size_t i = 0; i < N; i++) kfree(al[i]);
    expect_no_leaks(ktest_state_, &h0);
}

// Many pages, every byte distinct per offset: two pages mapped to the same
// frame would show up as a mismatch.
KTEST(kheap_large_block) {
    struct kheap_stats h0 = kheap_get_stats();
    const size_t big = (4 << 20) + 123;
    uint8_t *b = kmalloc(big);
    KASSERT(b != NULL);
    fill(b, big, 99);
    KEXPECT(filled(b, big, 99));
    uint64_t unmapped = 0, phys;
    for (size_t off = 0; off < big; off += PAGE_SIZE)
        if (!vmm_virt_to_phys(&kernel_space, (uint64_t)(b + off), &phys)) unmapped++;
    KEXPECT_EQ(unmapped, 0);
    kfree(b);
    expect_no_leaks(ktest_state_, &h0);
}

// Grow (moves), shrink (in place), and the NULL / 0 cases.
KTEST(kheap_krealloc) {
    struct kheap_stats h0 = kheap_get_stats();
    uint8_t *r = krealloc(NULL, 100);
    KASSERT(r != NULL);
    fill(r, 100, 7);
    uint8_t *g = krealloc(r, 10000);
    if (g == NULL) {
        KFAIL("krealloc grow failed");
        kfree(r);
        return;
    }
    KEXPECT(filled(g, 100, 7));
    fill(g, 10000, 8);
    uint8_t *s = krealloc(g, 50);
    KEXPECT_EQ(s, g);
    KEXPECT(filled(s, 50, 8));
    KEXPECT_EQ(krealloc(s, 0), NULL);
    expect_no_leaks(ktest_state_, &h0);
}

// A size: mostly small, sometimes a few pages, now and then hundreds of KiB.
static size_t random_size(void) {
    uint64_t r = rng() % 100;
    if (r < 70) return 1 + rng() % 128;
    if (r < 90) return 129 + rng() % 1920;
    if (r < 98) return 2048 + rng() % (30 * 1024);
    return 32 * 1024 + rng() % (480 * 1024);
}

static struct { void *p; size_t size; uint64_t seed; } slots[STRESS_SLOTS];

// Allocate, check, resize and free blocks of mixed sizes at random; the
// heap's counts match the test's all along. Then everything is freed: the
// heap is back where it was, has given back what it grew by (but for less
// than KHEAP_TRIM_MIN), and every page the PMM lost is mapped in the heap
// or holds a new page table.
KTEST(kheap_random_stress) {
    const struct pmm_stats pmm0 = pmm_get_stats();
    const struct vmm_stats vmm0 = vmm_get_stats();
    const struct kheap_stats h0 = kheap_get_stats();
    uint64_t live = 0, live_bytes = 0, bad = 0;
    for (uint64_t op = 0; op < STRESS_OPS && !bad; op++) {
        size_t i = rng() % STRESS_SLOTS;
        if (slots[i].p == NULL) {
            size_t n = random_size();
            uint64_t kind = rng() % 16;
            void *p = kind == 0 ? kmalloc_aligned(n, 1ull << (4 + rng() % 9)) : kind == 1 ? kcalloc(1, n) : kmalloc(n);
            if (p == NULL) {
                KFAIL("out of memory allocating %lu bytes at op %lu", (uint64_t)n, op);
                bad++;
                break;
            }
            if (kind == 1 && !all(p, n, 0)) KFAIL("kcalloc memory is not zeroed at op %lu", op);
            slots[i].p = p;
            slots[i].size = n;
            slots[i].seed = rng();
            fill(p, n, slots[i].seed);
            live++;
            live_bytes += n;
        } else if (rng() % 4 == 0) {
            size_t n = random_size();
            void *p = krealloc(slots[i].p, n);
            if (p == NULL) {
                KFAIL("krealloc to %lu bytes failed at op %lu", (uint64_t)n, op);
                bad++;
                break;
            }
            if (!filled(p, n < slots[i].size ? n : slots[i].size, slots[i].seed))
                KFAIL("krealloc'd block lost its contents at op %lu", op);
            live_bytes += n - slots[i].size;
            slots[i].p = p;
            slots[i].size = n;
            slots[i].seed = rng();
            fill(p, n, slots[i].seed);
        } else {
            if (!filled(slots[i].p, slots[i].size, slots[i].seed)) {
                KFAIL("block %p was overwritten (op %lu)", slots[i].p, op);
                bad++;
            }
            kfree(slots[i].p);
            slots[i].p = NULL;
            live--;
            live_bytes -= slots[i].size;
        }
        if (op % 1024 == 0) {
            kheap_check();
            struct kheap_stats h = kheap_get_stats();
            if (h.allocations != h0.allocations + live || h.used_bytes != h0.used_bytes + live_bytes) {
                KFAIL("at op %lu the heap counts %lu blocks / %lu bytes, the test %lu / %lu more than %lu / %lu", op,
                      h.allocations, h.used_bytes, live, live_bytes, h0.allocations, h0.used_bytes);
                bad++;
            }
        }
    }
    for (size_t i = 0; i < STRESS_SLOTS; i++) {
        if (slots[i].p == NULL) continue;
        if (!filled(slots[i].p, slots[i].size, slots[i].seed)) KFAIL("block %p was overwritten", slots[i].p);
        kfree(slots[i].p);
        slots[i].p = NULL;
    }
    expect_no_leaks(ktest_state_, &h0);

    struct kheap_stats h = kheap_get_stats();
    if (h0.allocations == 0) {
        KEXPECT_EQ(h.free_blocks, 1);
        KEXPECT_EQ(h.free_bytes, h.heap_bytes);
    }
    KEXPECT(h.heap_bytes < h0.heap_bytes + KHEAP_TRIM_MIN + PAGE_SIZE);
    // Either may be negative: the heap can end up smaller than it was.
    int64_t pages_gone = (int64_t)pmm0.free_pages - (int64_t)pmm_get_stats().free_pages;
    int64_t pages_kept = ((int64_t)h.heap_bytes - (int64_t)h0.heap_bytes) / (int64_t)PAGE_SIZE +
                         ((int64_t)vmm_get_stats().table_pages - (int64_t)vmm0.table_pages);
    KEXPECT_EQ(pages_gone, pages_kept);
    KEXPECT_EQ(h.total_allocs - h0.total_allocs, h.total_frees - h0.total_frees);
}
