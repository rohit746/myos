// Page tables (vmm.c). Running out of memory for a user address space:
// user allocations stop at the kernel's reserve, and vmm_map() fails
// instead of panicking when it can't get a page table. The kernel's own
// tables: below.

#include <arch.h>
#include <cpu.h>
#include <kprintf.h>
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

// ---------------------------------------------------------------------------
// The kernel's page tables: translation, mapping, and the permissions of the
// kernel image, probed by touching memory and catching the page fault.
// ---------------------------------------------------------------------------

#define MSR_PAT 0x277
#define CR0_WP  (1ull << 16)

// Page-fault error code bits.
#define PF_PRESENT (1u << 0) // protection violation (else: page not present)
#define PF_WRITE   (1u << 1)
#define PF_FETCH   (1u << 4)

extern char text_start[], kernel_end[];

// While a probe runs, a page fault records what happened and resumes at
// `probe_resume` instead of crashing.
static volatile uint64_t probe_resume, probe_error, probe_addr;
static volatile bool probe_faulted;

static void probe_page_fault(struct interrupt_frame *f) {
    if (probe_resume == 0)
        panic("vmm test: unexpected page fault at %p (rip %p, error 0x%lx)", (void *)read_cr2(), (void *)f->rip,
              f->error_code);
    probe_faulted = true;
    probe_error = f->error_code;
    probe_addr = read_cr2();
    f->rip = probe_resume;
    probe_resume = 0;
}

// Read a byte and write the same value back. True if it page-faulted.
static bool probe_write(volatile uint8_t *p) {
    probe_faulted = false;
    __asm__ volatile("leaq 1f(%%rip), %%rax\n\t"
                     "movq %%rax, %[resume]\n\t"
                     "movb (%[p]), %%cl\n\t"
                     "movb %%cl, (%[p])\n"
                     "1:"
                     : [resume] "=m"(probe_resume)
                     : [p] "r"(p)
                     : "rax", "rcx", "memory");
    probe_resume = 0;
    return probe_faulted;
}

// Jump to `code`. True if fetching it page-faulted. The code must be
// `jmp *%rax` so that it comes straight back if it does run.
static bool probe_exec(const volatile uint8_t *code) {
    probe_faulted = false;
    __asm__ volatile("leaq 1f(%%rip), %%rax\n\t"
                     "movq %%rax, %[resume]\n\t"
                     "jmp *%[code]\n"
                     "1:"
                     : [resume] "=m"(probe_resume)
                     : [code] "r"(code)
                     : "rax", "memory");
    probe_resume = 0;
    return probe_faulted;
}

static void expect_fault(struct ktest_state *ktest_state_, const char *what, bool faulted, const volatile void *addr,
                         uint64_t error) {
    if (!faulted) {
        KFAIL("%s did not page-fault", what);
        return;
    }
    if (probe_addr != (uint64_t)addr) KFAIL("%s faulted at %p, expected %p", what, (void *)probe_addr, addr);
    if (probe_error != error) KFAIL("%s faulted with error 0x%lx, expected 0x%lx", what, probe_error, error);
}

// A KTEST that probes: the page-fault handler is the probe's while its body
// runs, and put back even when a KASSERT ends the body early.
#define PROBE_KTEST(name)                                                                                      \
    static void name##_body(struct ktest_state *ktest_state_);                                                \
    KTEST(name) {                                                                                              \
        idt_set_handler(14, probe_page_fault);                                                                 \
        name##_body(ktest_state_);                                                                             \
        idt_set_handler(14, NULL);                                                                             \
    }                                                                                                          \
    static void name##_body(struct ktest_state *ktest_state_)

// `jmp *%rax`, placed in .data so it is not executable.
__attribute__((used, section(".data.vmm_probe"))) static uint8_t data_code[] = {0xff, 0xe0};
__attribute__((used, section(".rodata.vmm_probe"))) static const uint8_t rodata_byte[] = {0x5a};
static volatile uint8_t data_byte = 1;

KTEST(vmm_cpu_settings) {
    KEXPECT_EQ(read_cr3() & 0x000ffffffffff000ull, kernel_space.pml4);
    KEXPECT_EQ(read_cr0() & CR0_WP, CR0_WP);
    KEXPECT_EQ(rdmsr(MSR_PAT), VMM_PAT_LAYOUT);
}

// The kernel image maps to where the bootloader loaded it, and the HHDM
// maps a page (in large pages, at any offset) to itself.
KTEST(vmm_translates_kernel_and_hhdm) {
    uint64_t text, data;
    KASSERT(vmm_virt_to_phys(&kernel_space, (uint64_t)text_start, &text));
    KASSERT(vmm_virt_to_phys(&kernel_space, (uint64_t)&data_byte, &data));
    KEXPECT_EQ(text, ktest_kernel_phys + ((uint64_t)text_start - ktest_kernel_virt));
    KEXPECT_EQ(data, ktest_kernel_phys + ((uint64_t)&data_byte - ktest_kernel_virt));
    uint64_t page = pmm_alloc_page(), phys;
    KASSERT(page != 0);
    KEXPECT(vmm_virt_to_phys(&kernel_space, (uint64_t)phys_to_virt(page) + 0x123, &phys) && phys == page + 0x123);
    pmm_free_page(page);
}

// Map a page just past the kernel image, use it, unmap it: touching it
// then faults.
PROBE_KTEST(vmm_map_use_unmap) {
    uint64_t virt = ALIGN_UP((uint64_t)kernel_end, PAGE_SIZE) + PAGE_SIZE, phys;
    KASSERT(!vmm_virt_to_phys(&kernel_space, virt, &phys));
    uint64_t page = pmm_alloc_page();
    KASSERT(page != 0);
    if (!vmm_map(&kernel_space, virt, page, VMM_WRITE)) {
        KFAIL("vmm_map: out of memory");
        pmm_free_page(page);
        return;
    }
    KEXPECT(vmm_virt_to_phys(&kernel_space, virt + 8, &phys) && phys == page + 8);
    volatile uint64_t *v = (volatile uint64_t *)virt;
    volatile uint64_t *h = phys_to_virt(page);
    v[0] = 0x1122334455667788;
    h[1] = 0x8877665544332211;
    KEXPECT_EQ(h[0], 0x1122334455667788);
    KEXPECT_EQ(v[1], 0x8877665544332211);
    KEXPECT(!probe_write((volatile uint8_t *)virt));
    vmm_unmap(&kernel_space, virt);
    KEXPECT(!vmm_virt_to_phys(&kernel_space, virt, &phys));
    expect_fault(ktest_state_, "reading an unmapped page", probe_write((volatile uint8_t *)virt), (void *)virt, 0);
    pmm_free_page(page);
}

PROBE_KTEST(vmm_kernel_image_permissions) {
    KEXPECT(!probe_write(&data_byte));
    volatile uint8_t *code = (volatile uint8_t *)(uintptr_t)probe_write;
    expect_fault(ktest_state_, "writing .text", probe_write(code), code, PF_PRESENT | PF_WRITE);
    volatile uint8_t *ro = (volatile uint8_t *)rodata_byte;
    expect_fault(ktest_state_, "writing .rodata", probe_write(ro), ro, PF_PRESENT | PF_WRITE);
    if (vmm_get_stats().nx)
        expect_fault(ktest_state_, "executing .data", probe_exec(data_code), data_code, PF_PRESENT | PF_FETCH);
}
