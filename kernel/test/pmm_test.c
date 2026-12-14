// The page allocator (pmm.c): it manages the usable memory in the map, and
// hands out pages that don't overlap and come back.

#include <ktest.h>
#include <limine.h>
#include <memory.h>
#include <pmm.h>

#define TEST_PAGES 4096
#define TEST_RUN   64

static uint64_t pattern(uint64_t phys, uint64_t word) {
    return (phys * 0x9e3779b97f4a7c15ull) ^ (word * 0xbf58476d1ce4e5b9ull) ^ 0x5a5a5a5a5a5a5a5aull;
}

static bool in_usable_region(uint64_t phys, uint64_t len) {
    struct limine_memmap_response *mm = ktest_memmap;
    for (uint64_t i = 0; i < mm->entry_count; i++) {
        struct limine_memmap_entry *e = mm->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && phys >= e->base && phys + len <= e->base + e->length) return true;
    }
    return false;
}

// It manages exactly the whole pages of the usable regions, and right after
// pmm_init() every one of them was free or kept for itself.
KTEST(pmm_manages_the_usable_memory) {
    KASSERT(ktest_memmap != NULL);
    uint64_t usable = 0;
    for (uint64_t i = 0; i < ktest_memmap->entry_count; i++) {
        struct limine_memmap_entry *e = ktest_memmap->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE) continue;
        uint64_t first = ALIGN_UP(e->base, PAGE_SIZE) / PAGE_SIZE, end = ALIGN_DOWN(e->base + e->length, PAGE_SIZE) / PAGE_SIZE;
        if (end > first) usable += end - first;
    }
    struct pmm_stats st = pmm_get_stats();
    KEXPECT_EQ(st.total_pages, usable);
    KEXPECT_EQ(ktest_pmm_at_init.total_pages, usable);
    KEXPECT_EQ(ktest_pmm_at_init.free_pages + ktest_pmm_at_init.reserved_pages, ktest_pmm_at_init.total_pages);
}

// Pages allocated one by one, chained into a list through their first word
// and filled with a pattern unique to each: if two allocations ever
// overlapped, the chain or a pattern would break.
KTEST(pmm_pages_are_distinct_and_come_back) {
    const uint64_t start_free = pmm_get_stats().free_pages;
    uint64_t want = TEST_PAGES;
    if (want > start_free / 2) want = start_free / 2;
    const uint64_t words = PAGE_SIZE / sizeof(uint64_t);
    uint64_t head = 0, got = 0;
    for (; got < want; got++) {
        uint64_t p = pmm_alloc_page();
        if (p == 0) {
            KFAIL("out of memory after %lu pages", got);
            break;
        }
        if (!in_usable_region(p, PAGE_SIZE)) KFAIL("handed out %p, outside every usable region", (void *)p);
        uint64_t *v = phys_to_virt(p);
        v[0] = head;
        for (uint64_t k = 1; k < words; k++) v[k] = pattern(p, k);
        head = p;
    }
    KEXPECT_EQ(pmm_get_stats().free_pages, start_free - got);

    uint64_t seen = 0, corrupted = 0;
    for (uint64_t p = head; p != 0 && seen <= got; seen++) {
        uint64_t *v = phys_to_virt(p);
        for (uint64_t k = 1; k < words; k++)
            if (v[k] != pattern(p, k)) corrupted++;
        p = v[0];
    }
    KEXPECT_EQ(seen, got);
    KEXPECT_EQ(corrupted, 0);

    for (uint64_t p = head, n = 0; p != 0 && n < got; n++) {
        uint64_t next = ((uint64_t *)phys_to_virt(p))[0];
        pmm_free_page(p);
        p = next;
    }
    KEXPECT_EQ(pmm_get_stats().free_pages, start_free);
}

// A contiguous run: one HHDM range, every page inside usable memory.
KTEST(pmm_contiguous_run) {
    const uint64_t start_free = pmm_get_stats().free_pages;
    uint64_t run = pmm_alloc_contiguous(TEST_RUN);
    KASSERT(run != 0);
    KEXPECT(in_usable_region(run, TEST_RUN * PAGE_SIZE));
    const uint64_t words = TEST_RUN * PAGE_SIZE / sizeof(uint64_t);
    uint64_t *v = phys_to_virt(run), corrupted = 0;
    for (uint64_t k = 0; k < words; k++) v[k] = pattern(run, k);
    for (uint64_t k = 0; k < words; k++)
        if (v[k] != pattern(run, k)) corrupted++;
    KEXPECT_EQ(corrupted, 0);
    pmm_free_contiguous(run, TEST_RUN);
    KEXPECT_EQ(pmm_get_stats().free_pages, start_free);
}
