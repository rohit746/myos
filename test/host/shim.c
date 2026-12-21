// The rest of the kernel, as far as the code under test calls it. See host.h.
//
// There is one thread, so a lock only has to be free when it is taken. A
// thread that waits for the network runs the net thread instead.

#include <backtrace.h>
#include <console.h>
#include <errno.h>
#include <host.h>
#include <kheap.h>
#include <klog.h>
#include <memory.h>
#include <pmm.h>
#include <proc.h>
#include <sched.h>
#include <serial.h>
#include <smp.h>
#include <string.h>
#include <sync.h>
#include <time.h>
#include <vfs.h>
#include <vmm.h>

// ---------------------------------------------------------------------------
// Heap: kheap.h's rules on top of malloc, so the sanitizer sees every block
// ---------------------------------------------------------------------------

#define ALLOC_MAX ((size_t)512 << 20) // more than this is "out of memory"

void *kmalloc(size_t size) {
    if (size == 0 || size > ALLOC_MAX) return NULL;
    void *p = host_alloc(size);
    memset(p, KHEAP_POISON, size);
    return p;
}

void *kcalloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) return NULL;
    void *p = kmalloc(count * size);
    if (p) memset(p, 0, count * size);
    return p;
}

void *krealloc(void *ptr, size_t size) {
    if (size == 0) {
        host_free(ptr);
        return NULL;
    }
    return size > ALLOC_MAX ? NULL : host_realloc(ptr, size);
}

void kfree(void *ptr) { host_free(ptr); }

// ---------------------------------------------------------------------------
// Locks
// ---------------------------------------------------------------------------

uint64_t spin_lock_irqsave(struct spinlock *l) {
    CHECK(!l->locked, "spinlock \"%s\" taken twice", l->dep.name);
    l->locked = 1;
    return 0;
}

void spin_unlock_irqrestore(struct spinlock *l, uint64_t flags) {
    CHECK(l->locked, "spinlock \"%s\" let go while it is free", l->dep.name);
    l->locked = 0;
}

void mutex_init(struct mutex *m, const char *name) { *m = (struct mutex){.dep = {.name = name}}; }

void mutex_lock(struct mutex *m) {
    CHECK(!m->locked, "mutex \"%s\" taken twice", m->dep.name);
    m->locked = true;
}

void mutex_unlock(struct mutex *m) {
    CHECK(m->locked, "mutex \"%s\" let go while it is free", m->dep.name);
    m->locked = false;
}

bool mutex_held(const struct mutex *m) { return m->locked; }

void cond_init(struct condvar *c) { *c = (struct condvar){0}; }
void cond_broadcast(struct condvar *c) {}

void cond_wait(struct condvar *c, struct mutex *m) {
    mutex_unlock(m);
    host_net_pass();
    mutex_lock(m);
}

bool cond_wait_until(struct condvar *c, struct mutex *m, uint64_t deadline_ns) {
    cond_wait(c, m);
    return clock_monotonic_ns() < deadline_ns;
}

void preempt_disable(void) {}
void preempt_enable(void) {}

// ---------------------------------------------------------------------------
// The clock and the net thread
// ---------------------------------------------------------------------------

static uint64_t clock_ns = NS_PER_SEC;

uint64_t clock_monotonic_ns(void) { return clock_ns; }
void host_advance_ns(uint64_t ns) { clock_ns += ns; }

// It is always the same day.
bool clock_realtime_ns(int64_t *ns) {
    *ns = 0;
    return true;
}

void unix_to_date(int64_t seconds, struct date *d) { *d = (struct date){.year = 2026, .month = 2, .day = 28, .hour = 23}; }

static void (*net_thread)(void *arg);
static struct spinlock *net_wake_lock; // held where net_thread waits
static bool net_ran;

struct thread *thread_create(const char *name, void (*entry)(void *arg), void *arg) {
    static struct thread t;
    CHECK(net_thread == NULL && arg == NULL, "thread %s: only the net thread is expected", name);
    net_thread = entry;
    return &t;
}

size_t wait_queue_wake_all(struct wait_queue *wq) { return 0; }

// The net thread waits once a round: let it do one round, then leave it.
bool wait_queue_sleep_until(struct wait_queue *wq, struct spinlock *lock, uint64_t deadline_ns) {
    if (net_ran) {
        net_wake_lock = lock;
        host_escape();
    }
    net_ran = true;
    return false;
}

void host_net_pass(void) {
    host_advance_ns(2 * NS_PER_MS);
    if (net_thread == NULL) return;
    net_ran = false;
    host_run(net_thread, NULL);
    spin_unlock_irqrestore(net_wake_lock, 0);
}

void thread_sleep(uint64_t ms) {
    host_advance_ns(ms * NS_PER_MS);
    host_net_pass();
}

// ---------------------------------------------------------------------------
// Pages, for elf.c
// ---------------------------------------------------------------------------

#define MAX_PAGES 1024 // all the memory there is

uint64_t hhdm_offset; // 0: a physical address is a pointer

static struct {
    struct vmm_space *space;
    uint64_t virt, phys;
} pages[MAX_PAGES];
static size_t page_count, pages_out;

uint64_t pmm_alloc_user_page(void) {
    if (pages_out == MAX_PAGES) return 0;
    pages_out++;
    return virt_to_phys(host_alloc_page());
}

void pmm_free_page(uint64_t phys) {
    pages_out--;
    host_free(phys_to_virt(phys));
}

bool vmm_virt_to_phys(struct vmm_space *space, uint64_t virt, uint64_t *phys) {
    for (size_t i = 0; i < page_count; i++) {
        if (pages[i].space != space || pages[i].virt != ALIGN_DOWN(virt, PAGE_SIZE)) continue;
        *phys = pages[i].phys + virt % PAGE_SIZE;
        return true;
    }
    return false;
}

bool vmm_map(struct vmm_space *space, uint64_t virt, uint64_t phys, uint32_t flags) {
    uint64_t old;
    CHECK(virt % PAGE_SIZE == 0, "vmm_map: %#llx is not aligned", (unsigned long long)virt);
    CHECK(!vmm_virt_to_phys(space, virt, &old), "vmm_map: %#llx is mapped already", (unsigned long long)virt);
    pages[page_count].space = space;
    pages[page_count].virt = virt;
    pages[page_count++].phys = phys;
    return true;
}

size_t host_space_free(struct vmm_space *space) {
    size_t kept = 0, freed = 0;
    for (size_t i = 0; i < page_count; i++) {
        if (pages[i].space != space) {
            pages[kept++] = pages[i];
            continue;
        }
        pmm_free_page(pages[i].phys);
        freed++;
    }
    page_count = kept;
    return freed;
}

// ---------------------------------------------------------------------------
// The process making system calls, for socket.c. Its memory is the test's.
// ---------------------------------------------------------------------------

struct process *process_current(void) {
    static struct process p;
    static bool ready;
    for (int i = 0; !ready && i < PROC_MAX_FDS; i++) p.fds[i] = -1;
    ready = true;
    return &p;
}

int copy_from_user(void *dst, uint64_t user_src, size_t n) {
    memcpy(dst, (const void *)user_src, n);
    return 0;
}

int copy_to_user(uint64_t user_dst, const void *src, size_t n) {
    memcpy((void *)user_dst, src, n);
    return 0;
}

bool user_range_ok(uint64_t addr, size_t n, bool write) { return true; }

// ---------------------------------------------------------------------------
// Devices and printing
// ---------------------------------------------------------------------------

struct vnode *devfs_root(void) { return tmpfs_new(); }

void serial_putc(char c) { host_putc(c); }
void klog_putc(char c) {}
void console_putc(char c) {}
void console_flush(void) {}
void smp_poll(void) {}
unsigned smp_panic_begin(void) { return 1; }
void backtrace_print(uint64_t rip, uint64_t rbp) {}
