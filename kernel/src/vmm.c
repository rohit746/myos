// Virtual memory manager: builds the kernel's own page tables and switches to
// them, so the kernel no longer depends on the ones Limine left behind.
//
// x86-64 4-level paging: a virtual address picks one entry in each of four
// 512-entry tables (PML4 -> PDPT -> PD -> PT), 9 bits per level, and the low
// 12 bits are the offset in a 4 KiB page. A PDPT or PD entry with PS set maps
// a whole 1 GiB or 2 MiB page instead of pointing to the next table.
//
// Table pages come from the PMM and are reached through the HHDM, which is
// mapped at the same offset in Limine's tables and in ours.

#include <arch.h>
#include <cpu.h>
#include <kprintf.h>
#include <limine.h>
#include <memory.h>
#include <pmm.h>
#include <sched.h>
#include <smp.h>
#include <string.h>
#include <sync.h>
#include <vmm.h>

// Page-table entry bits.
#define PTE_PRESENT   (1ull << 0)
#define PTE_WRITE     (1ull << 1)
#define PTE_USER      (1ull << 2)
#define PTE_PWT       (1ull << 3)
#define PTE_PCD       (1ull << 4)
#define PTE_HUGE      (1ull << 7)  // PS in a PDPT/PD entry
#define PTE_PAT_4K    (1ull << 7)  // the PAT bit sits here in a 4 KiB entry...
#define PTE_PAT_LARGE (1ull << 12) // ...and here in a 2 MiB / 1 GiB entry
#define PTE_NX        (1ull << 63)
#define PTE_ADDR      0x000ffffffffff000ull

#define SIZE_2M (2ull << 20)
#define SIZE_1G (1ull << 30)

#define KERNEL_HALF 256 // first PML4 entry of the kernel half

#define EFER_NXE  (1ull << 11)
#define MSR_PAT   0x277
#define CR0_WP    (1ull << 16)

// Memory types in the PAT, chosen to match what Limine sets up (PAT0..5) so
// nothing already mapped changes type when we write the MSR:
//   0 WB  1 WT  2 UC-  3 UC  4 WP  5 WC  6 UC-  7 UC
// A page picks an entry with its PAT, PCD and PWT bits (index = PAT:PCD:PWT).
#define PAT_UC  0x00
#define PAT_WC  0x01
#define PAT_WT  0x04
#define PAT_WP  0x05
#define PAT_WB  0x06
#define PAT_UCM 0x07
#define PAT_LAYOUT                                                                              \
    ((uint64_t)PAT_WB | (uint64_t)PAT_WT << 8 | (uint64_t)PAT_UCM << 16 | (uint64_t)PAT_UC << 24 | \
     (uint64_t)PAT_WP << 32 | (uint64_t)PAT_WC << 40 | (uint64_t)PAT_UCM << 48 | (uint64_t)PAT_UC << 56)

struct vmm_space kernel_space;

static uint64_t nx_bit; // PTE_NX when the CPU has NX, else 0 (the bit is reserved)
static bool have_1g_pages;
static uint64_t kernel_phys_base, kernel_virt_base;
static struct vmm_stats stats;

// Every space's tables and `stats`: kernel_space is shared by every CPU, and
// user spaces share its kernel half. Taken under the heap's lock (kheap
// grows and shrinks through vmm_map/vmm_unmap_range); takes the PMM's.
static struct spinlock vmm_lock = SPINLOCK_INIT("page tables");

// Section bounds from kernel/linker.ld.
extern char requests_start[], requests_end[];
extern char text_start[], text_end[];
extern char rodata_start[], rodata_end[];
extern char data_start[], data_end[];
extern char kernel_end[];

static inline unsigned pt_index(uint64_t virt, int level) {
    return (virt >> (PAGE_SHIFT + 9 * (level - 1))) & 511;
}

static inline uint64_t level_size(int level) { return 1ull << (PAGE_SHIFT + 9 * (level - 1)); }

// A zeroed page for a table of `s`, or 0 if there is no memory. A user
// space's tables stop at the kernel's reserve (pmm.h).
static uint64_t alloc_table(struct vmm_space *s) {
    uint64_t phys = s == &kernel_space ? pmm_alloc_page() : pmm_alloc_user_page();
    if (phys == 0) return 0;
    memset(phys_to_virt(phys), 0, PAGE_SIZE);
    stats.table_pages++;
    s->pages++;
    return phys;
}

// The entry that maps `virt` at `level` (1 = PT, 2 = PD, 3 = PDPT), creating
// the tables above it when `create` is set. NULL if one is missing otherwise,
// or there is no memory to create it.
static uint64_t *walk(struct vmm_space *s, uint64_t virt, int level, bool create, bool user) {
    uint64_t *table = phys_to_virt(s->pml4);
    for (int l = 4; l > level; l--) {
        uint64_t *e = &table[pt_index(virt, l)];
        if (!(*e & PTE_PRESENT)) {
            if (!create) return NULL;
            uint64_t phys = alloc_table(s);
            if (phys == 0) return NULL;
            // Intermediate entries allow everything; the leaf decides.
            *e = phys | PTE_PRESENT | PTE_WRITE;
        }
        if (*e & PTE_HUGE)
            panic("vmm: %p is inside a %s page", (void *)virt, l == 3 ? "1 GiB" : "2 MiB");
        if (user) *e |= PTE_USER;
        table = phys_to_virt(*e & PTE_ADDR);
    }
    return &table[pt_index(virt, level)];
}

static uint64_t leaf_bits(uint32_t flags, int level) {
    uint64_t b = PTE_PRESENT;
    if (flags & VMM_WRITE) b |= PTE_WRITE;
    if (flags & VMM_USER) b |= PTE_USER;
    if (!(flags & VMM_EXEC)) b |= nx_bit;
    if (flags & VMM_WC) b |= (level > 1 ? PTE_PAT_LARGE : PTE_PAT_4K) | PTE_PWT; // PAT5
    else if (flags & VMM_UC) b |= PTE_PCD | PTE_PWT;                             // PAT3
    if (level > 1) b |= PTE_HUGE;
    return b;
}

// False if there is no memory for the tables.
static bool set_leaf(struct vmm_space *s, uint64_t virt, uint64_t phys, int level, uint32_t flags) {
    uint64_t *e = walk(s, virt, level, true, flags & VMM_USER);
    if (e == NULL) return false;
    if (*e & PTE_PRESENT) panic("vmm: %p is already mapped", (void *)virt);
    *e = phys | leaf_bits(flags, level);
    if (level == 3) stats.pages_1g++;
    else if (level == 2) stats.pages_2m++;
    else stats.pages_4k++;
    s->pages++;
    return true;
}

static bool is_active(struct vmm_space *s) { return (read_cr3() & PTE_ADDR) == s->pml4; }

// Map [virt, virt + size) to [phys, ...) with the largest pages that fit.
static void map_range(struct vmm_space *s, uint64_t virt, uint64_t phys, uint64_t size, uint32_t flags) {
    while (size > 0) {
        int level = 1;
        if (have_1g_pages && ((virt | phys) & (SIZE_1G - 1)) == 0 && size >= SIZE_1G) level = 3;
        else if (((virt | phys) & (SIZE_2M - 1)) == 0 && size >= SIZE_2M) level = 2;
        if (!set_leaf(s, virt, phys, level, flags)) panic("vmm: out of memory for the kernel's page tables");
        virt += level_size(level);
        phys += level_size(level);
        size -= level_size(level);
    }
}

bool vmm_map(struct vmm_space *s, uint64_t virt, uint64_t phys, uint32_t flags) {
    if ((virt | phys) & (PAGE_SIZE - 1))
        panic("vmm_map: %p -> %p is not page-aligned", (void *)virt, (void *)phys);
    // Not-present entries are never cached in the TLB, so no flush is needed.
    spin_lock(&vmm_lock);
    bool ok = set_leaf(s, virt, phys, 1, flags);
    spin_unlock(&vmm_lock);
    return ok;
}

void vmm_unmap_range(struct vmm_space *s, uint64_t virt, uint64_t pages, uint64_t *phys) {
    if (virt & (PAGE_SIZE - 1)) panic("vmm_unmap: %p is not page-aligned", (void *)virt);
    spin_lock(&vmm_lock);
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t v = virt + i * PAGE_SIZE;
        uint64_t *e = walk(s, v, 1, false, false);
        if (e == NULL || !(*e & PTE_PRESENT)) panic("vmm_unmap: %p is not mapped", (void *)v);
        phys[i] = *e & PTE_ADDR;
        *e = 0;
        stats.pages_4k--;
        s->pages--;
    }
    spin_unlock(&vmm_lock);
    // Kernel mappings are in every space, whichever one is loaded. Stay on
    // this CPU until both flushes are done, so none is missed.
    preempt_disable();
    if (is_active(s) || s == &kernel_space) tlb_flush_local(virt, pages);
    tlb_shootdown(s->pml4, virt, pages);
    preempt_enable();
}

void vmm_unmap(struct vmm_space *s, uint64_t virt) {
    uint64_t phys;
    vmm_unmap_range(s, virt, 1, &phys);
}


bool vmm_space_create(struct vmm_space *s) {
    uint64_t phys = pmm_alloc_user_page();
    if (phys == 0) return false;
    uint64_t *pml4 = phys_to_virt(phys);
    uint64_t *kernel = phys_to_virt(kernel_space.pml4);
    memset(pml4, 0, KERNEL_HALF * sizeof *pml4);
    memcpy(pml4 + KERNEL_HALF, kernel + KERNEL_HALF, (512 - KERNEL_HALF) * sizeof *pml4);
    s->pml4 = phys;
    s->pages = 1;
    spin_lock(&vmm_lock);
    stats.table_pages++;
    spin_unlock(&vmm_lock);
    return true;
}

// Free the table at `phys` (a level-`level` table of the lower half) and
// everything under it.
static void free_tree(uint64_t phys, int level) {
    uint64_t *table = phys_to_virt(phys);
    for (int i = 0; i < 512; i++) {
        uint64_t e = table[i];
        if (!(e & PTE_PRESENT)) continue;
        if (level > 1 && (e & PTE_HUGE)) panic("vmm: large page in a user address space");
        if (level > 1) {
            free_tree(e & PTE_ADDR, level - 1);
        } else {
            pmm_free_page(e & PTE_ADDR);
            stats.pages_4k--;
        }
    }
    pmm_free_page(phys);
    stats.table_pages--;
}

void vmm_space_destroy(struct vmm_space *s) {
    if (s == &kernel_space) panic("vmm_space_destroy: the kernel's space");
    if (is_active(s)) panic("vmm_space_destroy: the space is in use");
    spin_lock(&vmm_lock);
    uint64_t *pml4 = phys_to_virt(s->pml4);
    for (int i = 0; i < KERNEL_HALF; i++)
        if (pml4[i] & PTE_PRESENT) free_tree(pml4[i] & PTE_ADDR, 3);
    pmm_free_page(s->pml4);
    stats.table_pages--;
    spin_unlock(&vmm_lock);
    s->pml4 = 0;
    s->pages = 0;
}

bool vmm_user_accessible(struct vmm_space *s, uint64_t virt, bool write) {
    uint64_t need = PTE_PRESENT | PTE_USER | (write ? PTE_WRITE : 0);
    uint64_t *table = phys_to_virt(s->pml4);
    for (int level = 4; level >= 1; level--) {
        uint64_t e = table[pt_index(virt, level)];
        if ((e & need) != need) return false;
        if (level == 1 || (e & PTE_HUGE)) return true;
        table = phys_to_virt(e & PTE_ADDR);
    }
    return false;
}

static uint64_t mmio_next = VMM_MMIO_BASE;

volatile void *vmm_map_mmio(uint64_t phys, uint64_t size) {
    uint64_t start = ALIGN_DOWN(phys, PAGE_SIZE);
    uint64_t end = ALIGN_UP(phys + size, PAGE_SIZE);
    spin_lock(&vmm_lock);
    if (size == 0 || end <= start || end - start > VMM_MMIO_BASE + VMM_MMIO_SIZE - mmio_next)
        panic("vmm_map_mmio: no room to map %p (%lu bytes)", (void *)phys, size);
    uint64_t virt = mmio_next;
    mmio_next += end - start;
    spin_unlock(&vmm_lock);
    for (uint64_t p = start; p < end; p += PAGE_SIZE)
        if (!vmm_map(&kernel_space, virt + (p - start), p, VMM_WRITE | VMM_UC))
            panic("vmm_map_mmio: out of memory for page tables");
    return (volatile void *)(virt + (phys - start));
}

bool vmm_virt_to_phys(struct vmm_space *s, uint64_t virt, uint64_t *phys) {
    uint64_t *table = phys_to_virt(s->pml4);
    for (int level = 4; level >= 1; level--) {
        uint64_t e = table[pt_index(virt, level)];
        if (!(e & PTE_PRESENT)) return false;
        if (level == 1 || (level <= 3 && (e & PTE_HUGE))) {
            uint64_t size = level_size(level);
            *phys = (e & PTE_ADDR & ~(size - 1)) + (virt & (size - 1));
            return true;
        }
        table = phys_to_virt(e & PTE_ADDR);
    }
    return false;
}

struct vmm_stats vmm_get_stats(void) {
    spin_lock(&vmm_lock);
    struct vmm_stats st = stats;
    spin_unlock(&vmm_lock);
    return st;
}

// ---------------------------------------------------------------------------
// Building the kernel's tables.
// ---------------------------------------------------------------------------

static void map_kernel_section(const char *start, const char *end, uint32_t flags) {
    uint64_t v = ALIGN_DOWN((uint64_t)start, PAGE_SIZE);
    uint64_t e = ALIGN_UP((uint64_t)end, PAGE_SIZE);
    map_range(&kernel_space, v, v - kernel_virt_base + kernel_phys_base, e - v, flags);
}

// Which memory-map regions go in the HHDM: the ones Limine maps there for
// base revision 4 and later, so nothing reachable before the switch is lost.
static bool hhdm_flags(uint64_t type, uint32_t *flags) {
    switch (type) {
    case LIMINE_MEMMAP_USABLE:
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: // boot stack, Limine's responses
    case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES:
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
    case LIMINE_MEMMAP_ACPI_NVS:
    case LIMINE_MEMMAP_RESERVED_MAPPED:
        *flags = VMM_WRITE;
        return true;
    case LIMINE_MEMMAP_FRAMEBUFFER:
        *flags = VMM_WRITE | VMM_WC;
        return true;
    default:
        return false;
    }
}

static void map_hhdm(struct limine_memmap_response *mm) {
    // Regions are sorted and don't overlap. Join neighbours with the same
    // flags so that more of the map fits in large pages.
    uint64_t run_start = 0, run_end = 0;
    uint32_t run_flags = 0;
    for (uint64_t i = 0; i < mm->entry_count; i++) {
        struct limine_memmap_entry *r = mm->entries[i];
        uint32_t flags;
        if (!hhdm_flags(r->type, &flags)) continue;
        // Whole pages, like Limine (a partial page at either end is included).
        uint64_t start = ALIGN_DOWN(r->base, PAGE_SIZE);
        uint64_t end = ALIGN_UP(r->base + r->length, PAGE_SIZE);
        if (start < run_end) start = run_end; // shares a page with the previous region
        if (start >= end) continue;
        if (start == run_end && flags == run_flags) {
            run_end = end;
            continue;
        }
        if (run_end > run_start)
            map_range(&kernel_space, hhdm_offset + run_start, run_start, run_end - run_start, run_flags);
        run_start = start;
        run_end = end;
        run_flags = flags;
    }
    if (run_end > run_start)
        map_range(&kernel_space, hhdm_offset + run_start, run_start, run_end - run_start, run_flags);
    stats.hhdm_end = run_end;
}

static void program_pat(void) {
    uint32_t a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    if (!(d & (1u << 16))) panic("vmm: CPU has no PAT");
    if (rdmsr(MSR_PAT) == PAT_LAYOUT) return;
    // Write back dirty lines before any memory type changes. The CR3 load
    // in vmm_init() then flushes the TLB.
    __asm__ volatile("wbinvd" ::: "memory");
    wrmsr(MSR_PAT, PAT_LAYOUT);
}

void vmm_init(struct limine_memmap_response *mm, uint64_t kernel_phys, uint64_t kernel_virt) {
    kernel_phys_base = kernel_phys;
    kernel_virt_base = kernel_virt;

    uint32_t a, b, c, d;
    cpuid(0x80000001, 0, &a, &b, &c, &d);
    have_1g_pages = d & (1u << 26);
    if (d & (1u << 20)) {
        wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);
        nx_bit = PTE_NX;
        stats.nx = true;
    }
    program_pat();

    kernel_space.pml4 = alloc_table(&kernel_space);
    if (kernel_space.pml4 == 0) panic("vmm: out of memory for the kernel's page tables");

    // Limine writes its responses into the requests section; we only read them.
    map_kernel_section(requests_start, requests_end, VMM_WRITE);
    map_kernel_section(text_start, text_end, VMM_EXEC);
    map_kernel_section(rodata_start, rodata_end, 0);
    map_kernel_section(data_start, data_end, VMM_WRITE);
    map_hhdm(mm);

    // Give every kernel-half PML4 entry a table now, so that user address
    // spaces can share them all (vmm_space_create) and a kernel mapping
    // made later, under any of them, lands in tables every space has.
    uint64_t *pml4 = phys_to_virt(kernel_space.pml4);
    for (int i = KERNEL_HALF; i < 512; i++)
        if (!(pml4[i] & PTE_PRESENT)) {
            uint64_t phys = alloc_table(&kernel_space);
            if (phys == 0) panic("vmm: out of memory for the kernel's page tables");
            pml4[i] = phys | PTE_PRESENT | PTE_WRITE;
        }

    // Limine turns WP on; make sure it stays on so the kernel itself faults
    // when it writes to a read-only page.
    write_cr0(read_cr0() | CR0_WP);
    write_cr3(kernel_space.pml4);
}

void vmm_init_ap(void) {
    if (nx_bit) wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);
    program_pat();
    write_cr0(read_cr0() | CR0_WP);
    write_cr3(kernel_space.pml4);
}

// ---------------------------------------------------------------------------
// Boot self-test (moves into a KTEST once the test framework exists).
// ---------------------------------------------------------------------------

// Page-fault error code bits.
#define PF_PRESENT (1u << 0) // protection violation (else: page not present)
#define PF_WRITE   (1u << 1)
#define PF_FETCH   (1u << 4)

// While a probe runs, a page fault records what happened and resumes at
// `probe_resume` instead of crashing.
static volatile uint64_t probe_resume, probe_error, probe_addr;
static volatile bool probe_faulted;

static void probe_page_fault(struct interrupt_frame *f) {
    if (probe_resume == 0)
        panic("vmm self-test: unexpected page fault at %p (rip %p, error 0x%lx)", (void *)read_cr2(),
              (void *)f->rip, f->error_code);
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

static void expect_fault(const char *what, bool faulted, const volatile void *addr, uint64_t error) {
    if (!faulted) panic("vmm self-test: %s did not page-fault", what);
    if (probe_addr != (uint64_t)addr)
        panic("vmm self-test: %s faulted at %p, expected %p", what, (void *)probe_addr, addr);
    if (probe_error != error)
        panic("vmm self-test: %s faulted with error 0x%lx, expected 0x%lx", what, probe_error, error);
}

// `jmp *%rax`, placed in .data so it is not executable.
__attribute__((used, section(".data.vmm_probe"))) static uint8_t data_code[] = {0xff, 0xe0};
__attribute__((used, section(".rodata.vmm_probe"))) static const uint8_t rodata_byte[] = {0x5a};
static volatile uint8_t data_byte = 1;

static void expect_phys(const char *what, uint64_t virt, uint64_t want) {
    uint64_t got;
    if (!vmm_virt_to_phys(&kernel_space, virt, &got))
        panic("vmm self-test: %s (%p) is not mapped", what, (void *)virt);
    if (got != want)
        panic("vmm self-test: %s (%p) maps to %p, expected %p", what, (void *)virt, (void *)got,
              (void *)want);
}

void vmm_self_test(void) {
    if (!is_active(&kernel_space)) panic("vmm self-test: CR3 is not the kernel's page tables");
    if (!(read_cr0() & CR0_WP)) panic("vmm self-test: CR0.WP is off");
    if (rdmsr(MSR_PAT) != PAT_LAYOUT) panic("vmm self-test: PAT is 0x%lx", rdmsr(MSR_PAT));

    // Translation: the kernel image and the HHDM (large pages, odd offset).
    expect_phys(".text", (uint64_t)text_start, kernel_phys_base + (uint64_t)(text_start - kernel_virt_base));
    expect_phys(".data", (uint64_t)&data_byte, kernel_phys_base + ((uint64_t)&data_byte - kernel_virt_base));
    uint64_t page = pmm_alloc_page();
    if (page == 0) panic("vmm self-test: out of memory");
    expect_phys("HHDM", (uint64_t)phys_to_virt(page) + 0x123, page + 0x123);

    idt_set_handler(14, probe_page_fault);

    // Map a page just past the kernel image, use it, unmap it.
    uint64_t virt = ALIGN_UP((uint64_t)kernel_end, PAGE_SIZE) + PAGE_SIZE;
    uint64_t phys;
    if (vmm_virt_to_phys(&kernel_space, virt, &phys)) panic("vmm self-test: %p already mapped", (void *)virt);
    if (!vmm_map(&kernel_space, virt, page, VMM_WRITE)) panic("vmm self-test: out of memory");
    expect_phys("new mapping", virt + 8, page + 8);
    volatile uint64_t *v = (volatile uint64_t *)virt;
    volatile uint64_t *h = phys_to_virt(page);
    v[0] = 0x1122334455667788;
    h[1] = 0x8877665544332211;
    if (h[0] != 0x1122334455667788 || v[1] != 0x8877665544332211)
        panic("vmm self-test: new mapping and HHDM disagree");
    if (probe_write((volatile uint8_t *)virt)) panic("vmm self-test: writable mapping faulted");
    vmm_unmap(&kernel_space, virt);
    if (vmm_virt_to_phys(&kernel_space, virt, &phys)) panic("vmm self-test: page still mapped after unmap");
    expect_fault("reading an unmapped page", probe_write((volatile uint8_t *)virt), (void *)virt, 0);
    pmm_free_page(page);

    // Permissions on the kernel image.
    if (probe_write(&data_byte)) panic("vmm self-test: writing .data faulted");
    volatile uint8_t *code = (volatile uint8_t *)(uintptr_t)vmm_self_test;
    expect_fault("writing .text", probe_write(code), code, PF_PRESENT | PF_WRITE);
    volatile uint8_t *ro = (volatile uint8_t *)rodata_byte;
    expect_fault("writing .rodata", probe_write(ro), ro, PF_PRESENT | PF_WRITE);
    if (nx_bit)
        expect_fault("executing .data", probe_exec(data_code), data_code, PF_PRESENT | PF_FETCH);

    idt_set_handler(14, NULL);
}
