// Processes (proc.c): the ELF loader, on an image built in memory and on
// broken copies of it, and the built-in programs (user_programs.S) in ring
// 3. One makes every system call and checks the results, including -EFAULT
// for kernel and unmapped pointers; one reads a kernel address and one runs
// `cli`, and both get killed; several spin at once, at the same addresses
// in their own address spaces, and get preempted. None leaks memory. (The
// process tree and the file descriptors are checked from user space, by
// /bin/init, in `make test`.)

#include <arch.h>
#include <elf.h>
#include <errno.h>
#include <kheap.h>
#include <kprintf.h>
#include <ktest.h>
#include <memory.h>
#include <pmm.h>
#include <proc.h>
#include <sched.h>
#include <smp.h>
#include <string.h>
#include <time.h>
#include <vmm.h>

extern const char user_hello[], user_hello_end[];
extern const char user_kread[], user_kread_end[];
extern const char user_priv[], user_priv_end[];
extern const char user_spin[], user_spin_end[];

// Pages that are neither free nor in use by the heap or the page tables:
// what processes hold. Back where it started once they are all gone.
static uint64_t pages_held(void) {
    return pmm_get_stats().total_pages - pmm_get_stats().free_pages - kheap_get_stats().heap_bytes / PAGE_SIZE -
           vmm_get_stats().table_pages;
}

// Nothing the test's processes took is left over once they and their
// threads are freed.
#define PROC_KTEST(name)                                                         \
    static void name##_body(struct ktest_state *ktest_state_);                  \
    KTEST(name) {                                                                \
        size_t threads0 = sched_thread_count();                                  \
        uint64_t held0 = pages_held();                                           \
        uint64_t allocs0 = kheap_get_stats().allocations;                        \
        name##_body(ktest_state_);                                               \
        /* process_wait() returns before the thread has exited and is freed */  \
        KEXPECT(ktest_wait_threads(threads0, 5000));                             \
        KEXPECT_EQ(pages_held(), held0);                                         \
        KEXPECT_EQ(kheap_get_stats().allocations, allocs0);                      \
    }                                                                            \
    static void name##_body(struct ktest_state *ktest_state_)

// ---------------------------------------------------------------------------
// The ELF loader
// ---------------------------------------------------------------------------

// An ELF image of the `hello` program: one read-only, executable segment
// with the headers at its start (file offset 0) and the code at TEST_ENTRY,
// and one read/write segment that is all .bss.
#define TEST_VADDR     ((uint64_t)0x400000)
#define TEST_ENTRY     (TEST_VADDR + PAGE_SIZE)
#define TEST_BSS_VADDR ((uint64_t)0x600000)
#define TEST_BSS_SIZE  (3 * PAGE_SIZE + 5)

struct test_headers {
    Elf64_Ehdr h;
    Elf64_Phdr ph[2];
};

static size_t test_elf_size(void) { return PAGE_SIZE + (size_t)(user_hello_end - user_hello); }

// The test image, in a new buffer of test_elf_size() bytes (NULL if there
// is no memory).
static uint8_t *test_elf(void) {
    size_t size = test_elf_size();
    uint8_t *image = kmalloc(size);
    if (image == NULL) return NULL;
    struct test_headers t = {
        .h = {.e_ident = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT},
              .e_type = ET_EXEC,
              .e_machine = EM_X86_64,
              .e_version = EV_CURRENT,
              .e_entry = TEST_ENTRY,
              .e_phoff = sizeof(Elf64_Ehdr),
              .e_ehsize = sizeof(Elf64_Ehdr),
              .e_phentsize = sizeof(Elf64_Phdr),
              .e_phnum = 2},
        .ph = {{PT_LOAD, PF_R | PF_X, 0, TEST_VADDR, TEST_VADDR, size, size, PAGE_SIZE},
               {PT_LOAD, PF_R | PF_W, 0, TEST_BSS_VADDR, TEST_BSS_VADDR, 0, TEST_BSS_SIZE, PAGE_SIZE}},
    };
    memset(image, 0, size);
    memcpy(image, &t, sizeof t);
    memcpy(image + PAGE_SIZE, user_hello, (size_t)(user_hello_end - user_hello));
    return image;
}

// Images elf_load must refuse: each is the good one with one thing broken.
static const char *break_elf(int which, struct test_headers *t, size_t *size) {
    Elf64_Phdr *code = &t->ph[0], *bss = &t->ph[1];
    switch (which) {
    case 0: t->h.e_ident[1] = 'X'; return "not ELF";
    case 1: t->h.e_ident[4] = 1; return "32-bit";
    case 2: t->h.e_type = ET_DYN; return "position-independent";
    case 3: t->h.e_machine = 3; return "i386";
    case 4: t->h.e_phnum = 0; return "no program headers";
    case 5: t->h.e_phoff = *size - 8; return "headers past the end of the file";
    case 6: *size = sizeof t->h - 1; return "truncated header";
    case 7: code->p_filesz = code->p_memsz + 1; return "more file than memory";
    case 8: code->p_offset = PAGE_SIZE; return "bytes past the end of the file";
    case 9: bss->p_vaddr = 0xffffffff80000000; return "in the kernel half";
    case 10: bss->p_vaddr = USER_MMAP_BASE - PAGE_SIZE; return "runs into the mmap area";
    case 11: bss->p_memsz = UINT64_MAX - PAGE_SIZE; return "wraps around";
    case 12: bss->p_vaddr = PAGE_SIZE; return "below ELF_LOAD_MIN";
    case 13: bss->p_vaddr = TEST_VADDR + *size; return "shares a page with the code";
    case 14: t->h.e_entry = TEST_BSS_VADDR; return "entry not in an executable segment";
    case 15: bss->p_type = PT_INTERP; return "wants a dynamic linker";
    case 16: code->p_type = PT_NULL; return "the entry isn't loaded at all";
    }
    return NULL;
}

static uint64_t peek64(struct process *p, uint64_t virt) {
    uint64_t phys;
    if (!vmm_virt_to_phys(&p->space, virt, &phys)) return 0xdeadbeefdeadbeef;
    return *(uint64_t *)phys_to_virt(phys); // 8-byte aligned: one page
}

static void peek_string(struct process *p, uint64_t virt, char *buf, size_t size) {
    for (size_t i = 0; i < size; i++) {
        uint64_t phys;
        buf[i] = vmm_virt_to_phys(&p->space, virt + i, &phys) ? *(char *)phys_to_virt(phys) : '\0';
        if (buf[i] == '\0') return;
    }
    buf[size - 1] = '\0';
}

// Load the test image, check its memory and stack before it runs, run it.
PROC_KTEST(elf_loads_segments_argv_envp_auxv) {
    static char out[256];
    uint8_t *image = test_elf();
    KASSERT(image != NULL);
    char *argv[] = {"hello", "two words", NULL}, *envp[] = {"A=1", NULL};
    struct process *p;
    int err = process_create_elf("hello.elf", image, test_elf_size(), argv, envp, &p);
    kfree(image);
    if (err) {
        KFAIL("the test image did not load: %s", strerror(err));
        return;
    }

    // Code read-only, .bss writable and zero to its last byte, nothing past it.
    KEXPECT(vmm_user_accessible(&p->space, TEST_ENTRY, false));
    KEXPECT(!vmm_user_accessible(&p->space, TEST_ENTRY, true));
    for (uint64_t v = TEST_BSS_VADDR; v < TEST_BSS_VADDR + TEST_BSS_SIZE; v += PAGE_SIZE)
        if (!vmm_user_accessible(&p->space, v, true)) KFAIL(".bss page %p is not writable", (void *)v);
    KEXPECT_EQ(peek64(p, ALIGN_DOWN(TEST_BSS_VADDR + TEST_BSS_SIZE - 1, 8)), 0);
    uint64_t past;
    KEXPECT(!vmm_virt_to_phys(&p->space, ALIGN_UP(TEST_BSS_VADDR + TEST_BSS_SIZE, PAGE_SIZE), &past));

    // The stack: argc, argv, envp, the auxiliary vector.
    uint64_t sp = p->user_rsp;
    char s[32];
    KEXPECT_EQ(sp % 16, 0);
    KEXPECT_EQ(peek64(p, sp), 2);
    peek_string(p, peek64(p, sp + 16), s, sizeof s);
    KEXPECT_EQ(strcmp(s, "two words"), 0);
    KEXPECT_EQ(peek64(p, sp + 24), 0);
    peek_string(p, peek64(p, sp + 32), s, sizeof s);
    KEXPECT_EQ(strcmp(s, "A=1"), 0);
    KEXPECT_EQ(peek64(p, sp + 40), 0);
    uint64_t want[][2] = {{AT_PHDR, TEST_VADDR + sizeof(Elf64_Ehdr)}, {AT_PHENT, sizeof(Elf64_Phdr)},
                          {AT_PHNUM, 2}, {AT_PAGESZ, PAGE_SIZE}, {AT_ENTRY, TEST_ENTRY}, {AT_NULL, 0}};
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        uint64_t at = sp + 48 + i * 16;
        if (peek64(p, at) != want[i][0] || peek64(p, at + 8) != want[i][1])
            KFAIL("auxv[%lu] is (%lu, %p), not (%lu, %p)", i, peek64(p, at), (void *)peek64(p, at + 8), want[i][0],
                  (void *)want[i][1]);
    }

    p->out = out;
    p->out_size = sizeof out;
    out[0] = '\0';
    if (!process_start(p)) {
        KFAIL("process_start: no memory");
        process_free(p);
        return;
    }
    process_wait(p);
    KEXPECT_EQ(p->fault, -1);
    KEXPECT_EQ(p->status, 0);
    if (strcmp(out, "Hello from ring 3!\n") != 0) KFAIL("the program wrote \"%s\"", out);
    process_free(p);
}

#define BROKEN_ELFS 17

PROC_KTEST(elf_refuses_broken_images) {
    uint8_t *image = test_elf();
    uint8_t *bad = kmalloc(test_elf_size());
    if (image == NULL || bad == NULL) {
        KFAIL("no memory");
        kfree(image);
        kfree(bad);
        return;
    }
    char *argv[] = {"broken", NULL}, *envp[] = {NULL};
    for (int i = 0; i < BROKEN_ELFS; i++) {
        memcpy(bad, image, test_elf_size());
        size_t size = test_elf_size();
        const char *what = break_elf(i, (struct test_headers *)bad, &size);
        struct process *p;
        int err = process_create_elf("broken.elf", bad, size, argv, envp, &p);
        if (err != -ENOEXEC) {
            KFAIL("broken image %d (%s) gave %d, not -ENOEXEC", i, what, err);
            if (err == 0) process_free(p);
        }
    }
    kfree(bad);
    kfree(image);
}

// Arguments that don't fit on the stack.
PROC_KTEST(elf_arguments_too_big) {
    uint8_t *image = test_elf();
    char *big = kmalloc(USER_ARGS_MAX);
    if (image == NULL || big == NULL) {
        KFAIL("no memory");
        kfree(image);
        kfree(big);
        return;
    }
    memset(big, 'x', USER_ARGS_MAX - 1);
    big[USER_ARGS_MAX - 1] = '\0';
    char *argv[] = {"big", big, NULL}, *envp[] = {"A=1", NULL};
    struct process *p;
    int err = process_create_elf("big.elf", image, test_elf_size(), argv, envp, &p);
    KEXPECT_EQ(err, -E2BIG);
    if (err == 0) process_free(p);
    kfree(big);
    kfree(image);
}

// ---------------------------------------------------------------------------
// The built-in programs
// ---------------------------------------------------------------------------

// A built-in program's process, started, its output going to `out`.
static struct process *spawn(const char *start, const char *end, const char *name, uint64_t arg, char *out,
                             size_t size) {
    struct process *p = process_create(name, start, (size_t)(end - start), arg);
    if (p == NULL) return NULL;
    p->out = out;
    p->out_size = size;
    out[0] = '\0';
    if (!process_start(p)) {
        process_free(p);
        return NULL;
    }
    return p;
}

// Every system call, from ring 3: `hello` checks them and exits with the
// number of the check that failed.
PROC_KTEST(user_hello_makes_every_system_call) {
    static char out[256];
    struct process *p = spawn(user_hello, user_hello_end, "hello", 0, out, sizeof out);
    KASSERT(p != NULL);
    process_wait(p);
    if (p->fault != -1) KFAIL("killed by exception %d at rip %p (output: %s)", p->fault, (void *)p->fault_rip, out);
    else if (p->status != 0) KFAIL("failed its check %d (output: %s)", p->status, out);
    if (strcmp(out, "Hello from ring 3!\n") != 0) KFAIL("wrote \"%s\"", out);
    process_free(p);
}

static void expect_killed(struct ktest_state *ktest_state_, const char *start, const char *end, const char *name,
                          int vector, uint64_t error, uint64_t addr) {
    static char out[256];
    struct process *p = spawn(start, end, name, 0, out, sizeof out);
    KASSERT(p != NULL);
    process_wait(p);
    if (p->fault != vector)
        KFAIL("%s ended with status %d, fault %d; expected to be killed by exception %d (output: %s)", name, p->status,
              p->fault, vector, out);
    KEXPECT_EQ(p->fault_error, error);
    KEXPECT_EQ(p->fault_addr, addr);
    KEXPECT(p->fault_rip >= USER_CODE_BASE && p->fault_rip < USER_CODE_BASE + PAGE_SIZE);
    char want[64];
    ksnprintf(want, sizeof want, "process %lu (%s) killed: ", p->pid, name);
    if (memcmp(out, want, strlen(want)) != 0) KFAIL("%s was killed, but reported \"%s\"", name, out);
    process_free(p);
}

// A user read of a mapped kernel page: present, user mode, read.
PROC_KTEST(user_kernel_read_is_killed) {
    expect_killed(ktest_state_, user_kread, user_kread_end, "kread", 14, 1 | 4, 0xffffffff80000000);
}

// `cli` in ring 3: a general protection fault.
PROC_KTEST(user_privileged_instruction_is_killed) {
    expect_killed(ktest_state_, user_priv, user_priv_end, "priv", 13, 0, 0);
}

#define TEST_SPINNERS 2 // more than there are CPUs
#define TEST_SPIN_MS  100

// Processes that never make a system call still get preempted, and each
// keeps its own memory at the same addresses. More of them than there are
// CPUs, all started at once, or each could keep one to itself.
PROC_KTEST(user_spinners_are_preempted) {
    static char out[MAX_CPUS + TEST_SPINNERS][64];
    struct process *spin[MAX_CPUS + TEST_SPINNERS];
    unsigned spinners = smp_cpu_count() + TEST_SPINNERS, created = 0;
    uint64_t ticks = time_get_info().tsc_hz * TEST_SPIN_MS / 1000; // what `spin` takes
    for (; created < spinners; created++) {
        spin[created] = process_create("spin", user_spin, (size_t)(user_spin_end - user_spin), ticks);
        if (spin[created] == NULL) break;
        spin[created]->out = out[created];
        spin[created]->out_size = sizeof out[created];
        out[created][0] = '\0';
    }
    KEXPECT_EQ(created, spinners);
    unsigned started = 0;
    for (; started < created; started++)
        if (!process_start(spin[started])) break;
    KEXPECT_EQ(started, created);
    uint64_t least = UINT64_MAX;
    for (unsigned i = 0; i < created; i++) {
        if (i < started) {
            process_wait(spin[i]);
            if (spin[i]->fault != -1 || spin[i]->status != 0)
                KFAIL("spinner %u ended with status %d, fault %d (output: %s)", i, spin[i]->status, spin[i]->fault,
                      out[i]);
            if (spin[i]->switches < least) least = spin[i]->switches;
        }
        process_free(spin[i]);
    }
    if (least < 2) KFAIL("a spinner got the CPU only %lu times", least);
}
