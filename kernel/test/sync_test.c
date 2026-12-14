// Locks (sync.c): threads contending on a counter under each kind of lock
// always get exact totals, a condition variable passes every item through a
// small queue, timed waits time out or wake, and each debug check fires.

#include <cpu.h>
#include <kheap.h>
#include <kprintf.h>
#include <ktest.h>
#include <sched.h>
#include <sync.h>
#include <time.h>

#define TEST_THREADS    8
#define TEST_ITERS      2000 // per thread, for the mutex and the semaphore
#define TEST_SPIN_MS    200  // spinlock: every thread goes on until then
#define TEST_RACY_ITERS 50   // per thread, with no lock
#define TEST_SLOTS      3    // the counting semaphore's count
#define TEST_QUEUE      4    // condvar test: slots in the queue
#define TEST_ITEMS      1000 // condvar test: items per producer
#define TEST_TIMEOUT_MS 20000

// Each test's threads are gone, and freed, when it ends; so is everything
// they allocated.
#define THREADED_KTEST(name)                                                                       \
    static void name##_body(struct ktest_state *ktest_state_);                                    \
    KTEST(name) {                                                                                  \
        size_t threads0 = sched_thread_count();                                                    \
        uint64_t allocs0 = kheap_get_stats().allocations;                                          \
        name##_body(ktest_state_);                                                                 \
        if (!ktest_wait_threads(threads0, TEST_TIMEOUT_MS))                                        \
            KFAIL("%lu threads still there after %d ms", sched_thread_count() - threads0, TEST_TIMEOUT_MS); \
        KEXPECT_EQ(kheap_get_stats().allocations, allocs0);                                        \
    }                                                                                              \
    static void name##_body(struct ktest_state *ktest_state_)

enum test_kind { TEST_NO_LOCK, TEST_SPIN, TEST_MUTEX, TEST_SEM, TEST_SLOTS_SEM };

static enum test_kind test_kind;
static unsigned test_iters;
static uint64_t test_end_ns;          // not 0: run until then instead of test_iters times
static volatile uint64_t increments;  // what the counter should come to
static struct spinlock test_spin = SPINLOCK_INIT("ktest spinlock");
static struct mutex test_mutex;
static struct semaphore test_sem, test_slots;
static volatile uint64_t counter;
static volatile int last_thread;
static volatile uint64_t turns;       // times the counter changed hands between threads
static volatile unsigned finished;    // threads done
static volatile unsigned irqs_on;     // times interrupts were on under spin_lock_irqsave
static volatile unsigned preempted;   // times a spinlock holder lost the CPU
static volatile unsigned inside, most_inside; // counting semaphore: threads past sem_down

// Read, wait, write back: two threads in here at once lose an update.
static void bump(int me, bool yield) {
    if (last_thread != me) {
        last_thread = me;
        turns++;
    }
    uint64_t v = counter;
    if (yield) thread_yield();
    else
        for (int i = 0; i < 20; i++) pause();
    counter = v + 1;
}

static void contender(void *arg) {
    int me = (int)(uintptr_t)arg;
    unsigned i;
    for (i = 0; test_end_ns ? clock_monotonic_ns() < test_end_ns : i < test_iters; i++) {
        bool yield = i % 8 == 0; // with the lock held: others pile up on it
        switch (test_kind) {
        case TEST_NO_LOCK:
            bump(me, true);
            break;
        case TEST_SPIN: // no yield: a spinlock holder can't sleep
            if (i & 1) {
                uint64_t flags = spin_lock_irqsave(&test_spin);
                if (read_rflags() & RFLAGS_IF) irqs_on++;
                bump(me, false);
                spin_unlock_irqrestore(&test_spin, flags);
            } else {
                spin_lock(&test_spin);
                uint64_t switches = thread_current()->switches;
                bump(me, false);
                if (thread_current()->switches != switches) preempted++;
                spin_unlock(&test_spin);
            }
            break;
        case TEST_MUTEX:
            mutex_lock(&test_mutex);
            bump(me, yield);
            mutex_unlock(&test_mutex);
            break;
        case TEST_SEM:
            sem_down(&test_sem);
            bump(me, yield);
            sem_up(&test_sem);
            break;
        case TEST_SLOTS_SEM: {
            sem_down(&test_slots);
            unsigned now = __atomic_add_fetch(&inside, 1, __ATOMIC_SEQ_CST);
            unsigned most = most_inside;
            while (now > most && !__atomic_compare_exchange_n(&most_inside, &most, now, false, __ATOMIC_SEQ_CST,
                                                              __ATOMIC_SEQ_CST))
                ;
            thread_yield();
            __atomic_sub_fetch(&inside, 1, __ATOMIC_SEQ_CST);
            sem_up(&test_slots);
            break;
        }
        }
    }
    __atomic_add_fetch(&increments, i, __ATOMIC_RELAXED);
    __atomic_add_fetch(&finished, 1, __ATOMIC_RELAXED);
}

static bool wait_finished(unsigned want) {
    uint64_t t0 = clock_monotonic_ns();
    while (finished < want) {
        if (clock_monotonic_ns() - t0 > TEST_TIMEOUT_MS * NS_PER_MS) return false;
        thread_sleep(5);
    }
    return true;
}

// Run TEST_THREADS contenders on one kind of lock, `iters` times each or
// (iters 0) for `ms`. False if they could not all be started, or did not
// all finish (a deadlock?).
static bool contend(enum test_kind kind, unsigned iters, unsigned ms) {
    test_kind = kind;
    test_iters = iters;
    test_end_ns = iters ? 0 : clock_monotonic_ns() + ms * NS_PER_MS;
    increments = 0;
    counter = 0;
    turns = 0;
    last_thread = -1;
    finished = 0;
    unsigned started = 0;
    for (int i = 0; i < TEST_THREADS; i++) {
        char name[16];
        ksnprintf(name, sizeof name, "contender%d", i);
        if (thread_create(name, contender, (void *)(uintptr_t)i)) started++;
    }
    return wait_finished(started) && started == TEST_THREADS;
}

// The counter comes out exact, the threads took turns on the lock
// (preempted, or blocked on it), or the test proves nothing, and with
// `must_sleep` some blocked on it.
static void expect_exact(struct ktest_state *ktest_state_, enum test_kind kind, unsigned iters, unsigned ms,
                         bool must_sleep) {
    uint64_t sleeps0 = sync_sleeps();
    KASSERT(contend(kind, iters, ms));
    KEXPECT_EQ(counter, increments);
    KEXPECT(increments >= TEST_THREADS);
    if (turns <= TEST_THREADS) KFAIL("the threads never interleaved (%lu turns)", turns);
    if (must_sleep && sync_sleeps() == sleeps0) KFAIL("no thread ever blocked on the lock");
}

// Without a lock the test must notice: updates get lost.
THREADED_KTEST(sync_no_lock_loses_updates) {
    KASSERT(contend(TEST_NO_LOCK, TEST_RACY_ITERS, 0));
    KEXPECT(counter < (uint64_t)TEST_THREADS * TEST_RACY_ITERS);
}

// A spinlock holder runs with preemption off, and spin_lock_irqsave's with
// interrupts off too.
THREADED_KTEST(sync_spinlock_exact_count) {
    irqs_on = preempted = 0;
    expect_exact(ktest_state_, TEST_SPIN, 0, TEST_SPIN_MS, false);
    KEXPECT_EQ(irqs_on, 0);
    KEXPECT_EQ(preempted, 0);
}

THREADED_KTEST(sync_mutex_exact_count) {
    mutex_init(&test_mutex, "ktest mutex");
    expect_exact(ktest_state_, TEST_MUTEX, TEST_ITERS, 0, true);
}

THREADED_KTEST(sync_semaphore_exact_count) {
    sem_init(&test_sem, 1);
    expect_exact(ktest_state_, TEST_SEM, TEST_ITERS, 0, true);
}

THREADED_KTEST(sync_counting_semaphore_lets_its_count_in) {
    sem_init(&test_slots, TEST_SLOTS);
    most_inside = 0;
    KASSERT(contend(TEST_SLOTS_SEM, 200, 0));
    KEXPECT_EQ(most_inside, TEST_SLOTS);
}

// Condvar test: producers and consumers share a small queue.
static struct mutex queue_lock;
static struct condvar not_full, not_empty;
static uint64_t queue[TEST_QUEUE];
static unsigned queue_head, queue_len;
static volatile uint64_t consumed_sum, consumed_count;

static void producer(void *arg) {
    for (uint64_t v = 1; v <= TEST_ITEMS; v++) {
        mutex_lock(&queue_lock);
        while (queue_len == TEST_QUEUE) cond_wait(&not_full, &queue_lock);
        queue[(queue_head + queue_len) % TEST_QUEUE] = v;
        queue_len++;
        cond_signal(&not_empty);
        mutex_unlock(&queue_lock);
    }
    __atomic_add_fetch(&finished, 1, __ATOMIC_RELAXED);
}

static void consumer(void *arg) {
    for (unsigned i = 0; i < TEST_ITEMS; i++) {
        mutex_lock(&queue_lock);
        while (queue_len == 0) cond_wait(&not_empty, &queue_lock);
        uint64_t v = queue[queue_head];
        queue_head = (queue_head + 1) % TEST_QUEUE;
        queue_len--;
        consumed_sum += v;
        consumed_count++;
        cond_broadcast(&not_full);
        mutex_unlock(&queue_lock);
    }
    __atomic_add_fetch(&finished, 1, __ATOMIC_RELAXED);
}

THREADED_KTEST(sync_condvar_queue) {
    mutex_init(&queue_lock, "ktest queue");
    cond_init(&not_full);
    cond_init(&not_empty);
    queue_head = queue_len = 0;
    consumed_sum = consumed_count = 0;
    finished = 0;
    // In pairs, so that every item a producer puts in has a consumer.
    unsigned pairs = 0;
    for (int i = 0; i < TEST_THREADS / 2; i++) {
        if (thread_create("producer", producer, NULL) == NULL) break;
        if (thread_create("consumer", consumer, NULL) == NULL) {
            KFAIL("no memory for a consumer");
            return; // a producer without one would wait forever
        }
        pairs++;
    }
    KEXPECT_EQ(pairs, TEST_THREADS / 2);
    KASSERT(wait_finished(2 * pairs));
    KEXPECT_EQ(consumed_count, (uint64_t)pairs * TEST_ITEMS);
    KEXPECT_EQ(consumed_sum, (uint64_t)pairs * TEST_ITEMS * (TEST_ITEMS + 1) / 2);
    KEXPECT_EQ(queue_len, 0);
}

// ---------------------------------------------------------------------------
// The debug checks: each must fire exactly once.
// ---------------------------------------------------------------------------

static struct mutex check_mutex, order_a, order_b;
static struct spinlock check_spin = SPINLOCK_INIT("ktest held spinlock");
static struct spinlock order_x = SPINLOCK_INIT("ktest order x"), order_y = SPINLOCK_INIT("ktest order y"),
                       order_z = SPINLOCK_INIT("ktest order z");

static void expect_violation(struct ktest_state *ktest_state_, enum sync_violation kind) {
    enum sync_violation last;
    unsigned n = sync_take_violations(&last);
    if (n != 1 || last != kind) KFAIL("%u checks fired, the last of kind %d; expected one of kind %d", n, last, kind);
}

// The checks count instead of panicking while the body runs, and the
// running thread holds no lock afterwards.
#define CHECK_KTEST(name)                                                                \
    static void name##_body(struct ktest_state *ktest_state_);                          \
    KTEST(name) {                                                                        \
        size_t threads0 = sched_thread_count();                                          \
        sync_expect_violations(true);                                                    \
        name##_body(ktest_state_);                                                       \
        sync_expect_violations(false);                                                   \
        KEXPECT_EQ(thread_current()->locks_held, 0);                                     \
        KEXPECT_EQ(thread_current()->spins_held, 0);                                     \
        KEXPECT(ktest_wait_threads(threads0, TEST_TIMEOUT_MS));                          \
    }                                                                                    \
    static void name##_body(struct ktest_state *ktest_state_)

CHECK_KTEST(sync_check_sleep_holding_spinlock) {
    mutex_init(&check_mutex, "ktest check mutex");
    spin_lock(&check_spin);
    mutex_lock(&check_mutex);
    mutex_unlock(&check_mutex);
    spin_unlock(&check_spin);
    expect_violation(ktest_state_, SYNC_V_SLEEP);
}

CHECK_KTEST(sync_check_sleep_with_interrupts_off) {
    mutex_init(&check_mutex, "ktest check mutex");
    cli();
    mutex_lock(&check_mutex);
    mutex_unlock(&check_mutex);
    sti();
    expect_violation(ktest_state_, SYNC_V_SLEEP);
}

static void unlock_check_mutex(void *arg) {
    mutex_unlock(&check_mutex); // held by the test's thread
    __atomic_add_fetch(&finished, 1, __ATOMIC_RELAXED);
}

CHECK_KTEST(sync_check_unlock_another_threads_mutex) {
    mutex_init(&check_mutex, "ktest check mutex");
    mutex_lock(&check_mutex);
    finished = 0;
    if (thread_create("unlocker", unlock_check_mutex, NULL) == NULL || !wait_finished(1)) {
        KFAIL("the unlocker thread did not run");
        mutex_unlock(&check_mutex);
        return;
    }
    KEXPECT(mutex_held(&check_mutex)); // still the test's
    expect_violation(ktest_state_, SYNC_V_NOT_OWNER);
    mutex_unlock(&check_mutex);
}

CHECK_KTEST(sync_check_mutex_taken_twice) {
    mutex_init(&check_mutex, "ktest check mutex");
    mutex_lock(&check_mutex);
    mutex_lock(&check_mutex);
    expect_violation(ktest_state_, SYNC_V_RECURSIVE);
    mutex_unlock(&check_mutex);
}

CHECK_KTEST(sync_check_unlock_free_spinlock) {
    spin_unlock(&check_spin);
    expect_violation(ktest_state_, SYNC_V_NOT_OWNER);
}

// b after a, then a after b.
CHECK_KTEST(sync_check_lock_order) {
    mutex_init(&order_a, "ktest order a");
    mutex_init(&order_b, "ktest order b");
    mutex_lock(&order_a);
    mutex_lock(&order_b);
    mutex_unlock(&order_b);
    mutex_unlock(&order_a);
    mutex_lock(&order_b);
    mutex_lock(&order_a);
    mutex_unlock(&order_a);
    mutex_unlock(&order_b);
    expect_violation(ktest_state_, SYNC_V_ORDER);
}

// x, y, z, then x after z: wrong through y.
CHECK_KTEST(sync_check_lock_order_through_another_lock) {
    spin_lock(&order_x);
    spin_lock(&order_y);
    spin_unlock(&order_y);
    spin_unlock(&order_x);
    spin_lock(&order_y);
    spin_lock(&order_z);
    spin_unlock(&order_z);
    spin_unlock(&order_y);
    spin_lock(&order_z);
    spin_lock(&order_x);
    spin_unlock(&order_x);
    spin_unlock(&order_z);
    expect_violation(ktest_state_, SYNC_V_ORDER);
}

// ---------------------------------------------------------------------------
// Timed waits: one that nobody ends times out, and one that a thread ends
// returns as soon as it does.
// ---------------------------------------------------------------------------

static struct spinlock timed_lock = SPINLOCK_INIT("ktest timed wait");
static struct wait_queue timed_waiters = WAIT_QUEUE_INIT;

#define TEST_TIMED_MS 20

static void timed_waker(void *arg) {
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&timed_lock);
        bool waiting = timed_waiters.head != NULL;
        if (waiting) wait_queue_wake_all(&timed_waiters);
        spin_unlock_irqrestore(&timed_lock, flags);
        if (waiting) return;
        thread_sleep(1);
    }
}

KTEST(sync_timed_wait_times_out) {
    uint64_t flags = spin_lock_irqsave(&timed_lock);
    uint64_t t0 = clock_monotonic_ns();
    bool woken = wait_queue_sleep_until(&timed_waiters, &timed_lock, t0 + TEST_TIMED_MS * NS_PER_MS);
    uint64_t waited = clock_monotonic_ns() - t0;
    bool queued = timed_waiters.head != NULL;
    spin_unlock_irqrestore(&timed_lock, flags);
    KEXPECT(!woken);
    KEXPECT(!queued);
    if (waited < TEST_TIMED_MS * NS_PER_MS) KFAIL("returned after %lu us", waited / 1000);
}

THREADED_KTEST(sync_timed_wait_woken) {
    KASSERT(thread_create("timed waker", timed_waker, NULL) != NULL);
    uint64_t flags = spin_lock_irqsave(&timed_lock);
    uint64_t t0 = clock_monotonic_ns();
    bool woken = wait_queue_sleep_until(&timed_waiters, &timed_lock, t0 + TEST_TIMEOUT_MS * NS_PER_MS);
    uint64_t waited = clock_monotonic_ns() - t0;
    spin_unlock_irqrestore(&timed_lock, flags);
    if (!woken) KFAIL("timed out after %lu us although a thread woke it", waited / 1000);
}
