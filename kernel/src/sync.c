// Spinlocks, wait queues, mutexes, semaphores and condition variables, with
// debug checks. See sync.h.

#include <cpu.h>
#include <kheap.h>
#include <kprintf.h>
#include <sched.h>
#include <smp.h>
#include <string.h>
#include <sync.h>
#include <time.h>

// ---------------------------------------------------------------------------
// Debug checks
// ---------------------------------------------------------------------------

#ifdef MYOS_KTEST
// The KTESTs set `expecting` to count violations instead of panicking
// (sync.h). The operation that broke the rule is then skipped where it
// would do harm (an unlock of a lock the thread does not hold, or taking a
// lock again).
static bool expecting;
static enum sync_violation last_violation;
static unsigned violation_count;

static bool note_violation(enum sync_violation kind) {
    last_violation = kind;
    violation_count++;
    return true;
}

void sync_expect_violations(bool on) {
    expecting = on;
    violation_count = 0;
    last_violation = SYNC_V_NONE;
}

unsigned sync_take_violations(enum sync_violation *last) {
    unsigned n = violation_count;
    *last = last_violation;
    violation_count = 0;
    last_violation = SYNC_V_NONE;
    return n;
}

// Panic with the message, or, in a KTEST, note the violation and evaluate
// to true.
#define violation(kind, ...) (expecting ? note_violation(kind) : (panic(__VA_ARGS__), true))
#else
#define expecting false
#define violation(kind, ...) (panic(__VA_ARGS__), true)
#endif

static const char *thread_name(const struct thread *t) { return t ? t->name : "(before the scheduler)"; }

static const char *lock_name(const struct lock_dep *d) { return d->name ? d->name : "(internal)"; }

// The spinlock the thread took last, for messages.
static const char *spin_name(const struct thread *t) {
    for (unsigned i = t->locks_held; i-- > 0;)
        if (t->held[i]->spin) return t->held[i]->name;
    return "(internal)";
}

void might_sleep(const char *what) {
    struct thread *t = thread_current();
    if (t == NULL) return; // before the scheduler: nothing can sleep yet, nor needs to
    if (t->spins_held)
        violation(SYNC_V_SLEEP, "%s: thread %s may sleep while holding spinlock %s", what, t->name, spin_name(t));
    else if (!(read_rflags() & RFLAGS_IF))
        violation(SYNC_V_SLEEP, "%s: thread %s may sleep with interrupts off (in an interrupt handler?)", what, t->name);
}

// Lock order. Every lock name is a class; taken_after[a] has bit b set once
// class b has been taken while class a was held. Taking b while holding a
// is wrong if a is reachable from b: some thread may hold b and wait for a.
#define LOCK_CLASSES 64

static const char *class_names[LOCK_CLASSES];
static uint64_t taken_after[LOCK_CLASSES];
static unsigned class_count;
static struct raw_spinlock classes_lock; // the three above and lock_dep.class_id, from any CPU

// The lock's class number, or -1 once the table is full (then new classes
// are not checked).
static int lock_class(struct lock_dep *d) {
    if (d->class_id) return d->class_id - 1;
    for (unsigned i = 0; i < class_count; i++) {
        if (strcmp(class_names[i], d->name) == 0) {
            d->class_id = i + 1;
            return i;
        }
    }
    if (class_count == LOCK_CLASSES) return -1;
    class_names[class_count] = d->name;
    d->class_id = ++class_count;
    return class_count - 1;
}

static bool reaches(int from, int to) {
    uint64_t seen = 1ull << from, todo = seen;
    while (todo) {
        int c = __builtin_ctzll(todo);
        todo &= todo - 1;
        uint64_t next = taken_after[c] & ~seen;
        if (next & (1ull << to)) return true;
        seen |= next;
        todo |= next;
    }
    return false;
}

// The running thread is about to take the lock: check the order against
// the locks it holds, and add it to them.
static void lock_acquire(struct lock_dep *d) {
    struct thread *t = thread_current();
    if (t == NULL || d->name == NULL) return;
    uint64_t flags = read_rflags();
    cli();
    raw_spin_lock(&classes_lock);
    int c = lock_class(d);
    for (unsigned i = 0; c >= 0 && i < t->locks_held; i++) {
        int h = t->held[i]->class_id - 1;
        if (h < 0 || h == c || (taken_after[h] & (1ull << c))) continue;
        if (reaches(c, h)) {
            if (!expecting) raw_spin_unlock(&classes_lock); // to panic
            violation(SYNC_V_ORDER,
                      "lock order: thread %s takes %s while holding %s, but %s has been taken while holding %s "
                      "(possible deadlock)",
                      t->name, d->name, t->held[i]->name, t->held[i]->name, d->name);
            continue;
        }
        taken_after[h] |= 1ull << c;
    }
    raw_spin_unlock(&classes_lock);
    if (t->locks_held == THREAD_LOCKS_MAX)
        panic("thread %s holds more than %d locks (taking %s)", t->name, THREAD_LOCKS_MAX, d->name);
    t->held[t->locks_held++] = d;
    if (flags & RFLAGS_IF) sti();
}

static void lock_release(const struct lock_dep *d) {
    struct thread *t = thread_current();
    if (t == NULL || d->name == NULL) return;
    uint64_t flags = read_rflags();
    cli();
    for (unsigned i = t->locks_held; i-- > 0;) {
        if (t->held[i] != d) continue;
        for (; i + 1 < t->locks_held; i++) t->held[i] = t->held[i + 1];
        t->locks_held--;
        break;
    }
    if (flags & RFLAGS_IF) sti();
}

// ---------------------------------------------------------------------------
// Spinlocks
// ---------------------------------------------------------------------------

void spin_init(struct spinlock *l, const char *name) { *l = (struct spinlock)SPINLOCK_INIT(name); }

void spin_lock(struct spinlock *l) {
    preempt_disable();
    struct thread *t = thread_current();
    // A spinlock's holder never sleeps or gets preempted, so the only way
    // to find it held by this thread is to have taken it already, here or
    // in the code an interrupt handler interrupted. Spinning would never end.
    if (l->locked && l->owner == t &&
        violation(SYNC_V_RECURSIVE, "spin_lock: %s already holds spinlock %s (deadlock)", thread_name(t),
                  lock_name(&l->dep))) {
        preempt_enable();
        return;
    }
    lock_acquire(&l->dep);
    while (__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE)) {
        while (l->locked) {
            pause();
            smp_poll(); // the holder may be waiting for this CPU's TLB flush (smp.h)
        }
    }
    l->owner = t;
    if (t) t->spins_held++;
}

// Let go of the lock but leave preemption off. False if the thread did not
// hold it (in a KTEST).
static bool spin_release(struct spinlock *l) {
    struct thread *t = thread_current();
    if ((!l->locked || l->owner != t) &&
        violation(SYNC_V_NOT_OWNER, "spin_unlock: %s unlocks spinlock %s, which %s%s", thread_name(t),
                  lock_name(&l->dep), l->locked ? "is held by " : "is not held",
                  l->locked ? thread_name(l->owner) : ""))
        return false;
    lock_release(&l->dep);
    if (t) t->spins_held--;
    l->owner = NULL;
    __atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE);
    return true;
}

void spin_unlock(struct spinlock *l) {
    if (spin_release(l)) preempt_enable();
}

uint64_t spin_lock_irqsave(struct spinlock *l) {
    uint64_t flags = read_rflags();
    cli();
    spin_lock(l);
    return flags;
}

// Interrupts go back on before preemption does, so a switch that was put
// off while the lock was held happens now rather than on the next tick.
void spin_unlock_irqrestore(struct spinlock *l, uint64_t flags) {
    bool held = spin_release(l);
    if (flags & RFLAGS_IF) sti();
    if (held) preempt_enable();
}

// ---------------------------------------------------------------------------
// Wait queues
// ---------------------------------------------------------------------------

#ifdef MYOS_KTEST
static uint64_t sleeps; // times a thread blocked on a wait queue

uint64_t sync_sleeps(void) { return __atomic_load_n(&sleeps, __ATOMIC_RELAXED); }
#endif

// Put `t` at the back of `wq`. Once the lock is let go another CPU may wake
// it before it has blocked: `blocking` tells thread_wake() so (sched.h).
static void enqueue_waiter(struct wait_queue *wq, struct thread *t) {
    t->wait_next = NULL;
    t->blocking = true;
    if (wq->tail) wq->tail->wait_next = t;
    else wq->head = t;
    wq->tail = t;
#ifdef MYOS_KTEST
    __atomic_add_fetch(&sleeps, 1, __ATOMIC_RELAXED);
#endif
}

void wait_queue_sleep(struct wait_queue *wq, struct spinlock *lock) {
    struct thread *t = thread_current();
    if (t == NULL) panic("wait_queue_sleep: no threads yet (lock %s)", lock_name(&lock->dep));
    if (read_rflags() & RFLAGS_IF)
        panic("wait_queue_sleep: lock %s must be taken with spin_lock_irqsave", lock_name(&lock->dep));
    enqueue_waiter(wq, t);
    // Interrupts stay off from here until the switch, so nothing on this
    // CPU can wake the thread before it is off the CPU; another CPU's
    // wake-up is noted (enqueue_waiter).
    spin_unlock(lock);
    if (t->spins_held) panic("thread %s sleeps while holding spinlock %s", t->name, spin_name(t));
    sched_block();
    spin_lock(lock);
}

bool wait_queue_sleep_until(struct wait_queue *wq, struct spinlock *lock, uint64_t deadline_ns) {
    struct thread *t = thread_current();
    if (t == NULL) panic("wait_queue_sleep_until: no threads yet (lock %s)", lock_name(&lock->dep));
    if (read_rflags() & RFLAGS_IF)
        panic("wait_queue_sleep_until: lock %s must be taken with spin_lock_irqsave", lock_name(&lock->dep));
    enqueue_waiter(wq, t);
    spin_unlock(lock);
    if (t->spins_held) panic("thread %s sleeps while holding spinlock %s", t->name, spin_name(t));
    sched_block_until(deadline_ns);
    spin_lock(lock);
    // Still on the queue: the deadline woke it, not a wake-up. The lock is
    // held again, so nothing else can take it off meanwhile.
    bool woken = true;
    for (struct thread **p = &wq->head, *prev = NULL; *p; prev = *p, p = &(*p)->wait_next) {
        if (*p != t) continue;
        *p = t->wait_next;
        if (wq->tail == t) wq->tail = prev;
        t->wait_next = NULL;
        woken = false;
        break;
    }
    t->timed_block = false;
    return woken;
}

struct thread *wait_queue_wake_one(struct wait_queue *wq) {
    struct thread *t = wq->head;
    if (t == NULL) return NULL;
    wq->head = t->wait_next;
    if (wq->head == NULL) wq->tail = NULL;
    t->wait_next = NULL;
    thread_wake(t);
    return t;
}

size_t wait_queue_wake_all(struct wait_queue *wq) {
    size_t n = 0;
    while (wait_queue_wake_one(wq)) n++;
    return n;
}

// ---------------------------------------------------------------------------
// Mutexes
// ---------------------------------------------------------------------------

void mutex_init(struct mutex *m, const char *name) {
    *m = (struct mutex){.guard = SPINLOCK_INIT(NULL), .dep = {.name = name}};
}

void mutex_lock(struct mutex *m) {
    might_sleep("mutex_lock");
    struct thread *t = thread_current();
    if (m->locked && m->owner == t &&
        violation(SYNC_V_RECURSIVE, "mutex_lock: %s already holds mutex %s (deadlock)", thread_name(t), m->dep.name))
        return;
    lock_acquire(&m->dep);
    uint64_t flags = spin_lock_irqsave(&m->guard);
    if (!m->locked) {
        m->locked = true;
        m->owner = t;
    } else {
        if (t == NULL) panic("mutex_lock: mutex %s is held before the scheduler started", m->dep.name);
        wait_queue_sleep(&m->waiters, &m->guard); // mutex_unlock hands it over
        if (m->owner != t) panic("mutex_lock: %s woke up without mutex %s", t->name, m->dep.name);
    }
    spin_unlock_irqrestore(&m->guard, flags);
}

void mutex_unlock(struct mutex *m) {
    struct thread *t = thread_current();
    uint64_t flags = spin_lock_irqsave(&m->guard);
    if ((!m->locked || m->owner != t) &&
        violation(SYNC_V_NOT_OWNER, "mutex_unlock: %s unlocks mutex %s, which %s%s", thread_name(t), m->dep.name,
                  m->locked ? "is held by " : "is not held", m->locked ? thread_name(m->owner) : "")) {
        spin_unlock_irqrestore(&m->guard, flags);
        return;
    }
    lock_release(&m->dep);
    struct thread *next = wait_queue_wake_one(&m->waiters);
    m->owner = next;
    m->locked = next != NULL;
    spin_unlock_irqrestore(&m->guard, flags);
}

bool mutex_held(const struct mutex *m) { return m->locked && m->owner == thread_current(); }

// ---------------------------------------------------------------------------
// Semaphores
// ---------------------------------------------------------------------------

void sem_init(struct semaphore *s, uint64_t count) {
    *s = (struct semaphore){.guard = SPINLOCK_INIT(NULL), .count = count};
}

void sem_down(struct semaphore *s) {
    might_sleep("sem_down");
    uint64_t flags = spin_lock_irqsave(&s->guard);
    if (s->count) {
        s->count--;
    } else {
        if (thread_current() == NULL) panic("sem_down: semaphore at 0 before the scheduler started");
        wait_queue_sleep(&s->waiters, &s->guard); // sem_up hands its count over
    }
    spin_unlock_irqrestore(&s->guard, flags);
}

void sem_up(struct semaphore *s) {
    uint64_t flags = spin_lock_irqsave(&s->guard);
    if (wait_queue_wake_one(&s->waiters) == NULL) s->count++;
    spin_unlock_irqrestore(&s->guard, flags);
}

// ---------------------------------------------------------------------------
// Condition variables
// ---------------------------------------------------------------------------

void cond_init(struct condvar *c) { *c = (struct condvar){.guard = SPINLOCK_INIT(NULL)}; }

void cond_wait(struct condvar *c, struct mutex *m) {
    might_sleep("cond_wait");
    if (!mutex_held(m) &&
        violation(SYNC_V_NOT_OWNER, "cond_wait: %s waits without holding mutex %s", thread_name(thread_current()),
                  m->dep.name))
        return;
    // The thread is on the queue before the mutex is free, and a signal
    // needs c->guard, so none can come in between and be missed.
    uint64_t flags = spin_lock_irqsave(&c->guard);
    mutex_unlock(m);
    wait_queue_sleep(&c->waiters, &c->guard);
    spin_unlock_irqrestore(&c->guard, flags);
    mutex_lock(m);
}

bool cond_wait_until(struct condvar *c, struct mutex *m, uint64_t deadline_ns) {
    might_sleep("cond_wait_until");
    if (!mutex_held(m) &&
        violation(SYNC_V_NOT_OWNER, "cond_wait_until: %s waits without holding mutex %s", thread_name(thread_current()),
                  m->dep.name))
        return false;
    uint64_t flags = spin_lock_irqsave(&c->guard);
    mutex_unlock(m);
    bool woken = wait_queue_sleep_until(&c->waiters, &c->guard, deadline_ns);
    spin_unlock_irqrestore(&c->guard, flags);
    mutex_lock(m);
    return woken;
}

void cond_signal(struct condvar *c) {
    uint64_t flags = spin_lock_irqsave(&c->guard);
    wait_queue_wake_one(&c->waiters);
    spin_unlock_irqrestore(&c->guard, flags);
}

void cond_broadcast(struct condvar *c) {
    uint64_t flags = spin_lock_irqsave(&c->guard);
    wait_queue_wake_all(&c->waiters);
    spin_unlock_irqrestore(&c->guard, flags);
}
