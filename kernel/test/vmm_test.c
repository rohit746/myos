// Running out of memory for a user address space: user allocations stop at
// the kernel's reserve, and vmm_map() fails instead of panicking when it
// can't get a page table.

#include <ktest.h>
#include <memory.h>
#include <pmm.h>
#include <proc.h>
#include <vmm.h>

KTEST(vmm_map_fails_without_memory_for_page_tables) {
    uint64_t free_before = pmm_get_stats().free_pages;
    struct vmm_space s;
    KASSERT(vmm_space_create(&s));
    KEXPECT_EQ(s.pages, 1);

    // Take every page a user process could get, chained through their first
    // word. The last one is kept to map.
    uint64_t head = 0, page;
    while ((page = pmm_alloc_user_page()) != 0) {
        *(uint64_t *)phys_to_virt(page) = head;
        head = page;
    }
    KASSERT(head != 0);
    KEXPECT_EQ(pmm_get_stats().free_pages <= PMM_KERNEL_RESERVE, 1);
    // The reserve is still there for the kernel.
    uint64_t kernel_page = pmm_alloc_page();
    KEXPECT_EQ(kernel_page != 0, 1);
    if (kernel_page) pmm_free_page(kernel_page);

    // Nothing is mapped in the space yet, so this page needs a PDPT, a PD
    // and a PT: there is no memory for them.
    uint64_t data = head;
    head = *(uint64_t *)phys_to_virt(data);
    uint64_t phys;
    KEXPECT_EQ(vmm_map(&s, USER_MMAP_BASE, data, VMM_USER | VMM_WRITE), 0);
    KEXPECT_EQ(vmm_virt_to_phys(&s, USER_MMAP_BASE, &phys), 0);
    KEXPECT_EQ(s.pages, 1);

    // With the memory back, the same mapping works.
    while (head) {
        uint64_t next = *(uint64_t *)phys_to_virt(head);
        pmm_free_page(head);
        head = next;
    }
    KEXPECT_EQ(vmm_map(&s, USER_MMAP_BASE, data, VMM_USER | VMM_WRITE), 1);
    KEXPECT_EQ(vmm_virt_to_phys(&s, USER_MMAP_BASE, &phys) && phys == data, 1);
    KEXPECT_EQ(s.pages, 5); // the PML4, PDPT, PD, PT and the page

    // The space owns the page now: destroying it gives everything back.
    vmm_space_destroy(&s);
    KEXPECT_EQ(pmm_get_stats().free_pages, free_before);
}
