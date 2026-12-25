/* Tasks: many lightweight threads on one worker thread per CPU (D12, option B). Compiled once per program and
   linked in, because the scheduler's state must exist once; runtime.h, which every package includes, declares what
   it offers.

   A task runs on its own stack until it finishes or waits. Waiting goes through a parker (runtime.h), which switches
   a task out and blocks a plain thread on a condition variable, so channels, Mutex and select serve both. */

#include "runtime.h"

#if !defined(ASTER_RUNTIME_ABI) || ASTER_RUNTIME_ABI != 2
#error "@aster/task requires ASTER_RUNTIME_ABI == 2 (Aster v0.0.9)"
#endif

#include <sys/mman.h>

/* The sanitizers must be told about every stack switch. clang says it is building for one with __has_feature, gcc
   (before 14 without __has_feature) with __SANITIZE_ADDRESS__ and __SANITIZE_THREAD__. */
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ASTER_ASAN 1
#endif
#if __has_feature(thread_sanitizer)
#define ASTER_TSAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(ASTER_ASAN)
#define ASTER_ASAN 1
#endif
#if defined(__SANITIZE_THREAD__) && !defined(ASTER_TSAN)
#define ASTER_TSAN 1
#endif
#if ASTER_ASAN
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>
#endif
#if ASTER_TSAN
#include <sanitizer/tsan_interface.h>
#endif

/* ASTER_NO_TASK_SWITCH forces the fallback, for testing it. */
#if !defined(ASTER_NO_TASK_SWITCH) && (defined(__aarch64__) || (defined(__x86_64__) && !defined(_WIN32)))
#define ASTER_TASK_SWITCH 1
#endif

/* Process-wide runtime state for fork-join throttling. */
static atomic_int aster_join_threads;

/* --- Who is running: a task, or a plain thread --- */

typedef struct AsterWorker AsterWorker;

static _Thread_local AsterTask* tls_task;
static _Thread_local AsterWorker* tls_worker;

/* Read through functions the compiler cannot inline: a task can resume on another thread, so the address of a
   thread-local must not be kept across a switch. */
__attribute__((noinline)) static AsterTask* current_task(void) {
    __asm__ volatile("" ::: "memory");
    return tls_task;
}

__attribute__((noinline)) static AsterWorker* current_worker(void) {
    __asm__ volatile("" ::: "memory");
    return tls_worker;
}

/* --- Tasks and workers --- */

enum {
    TASK_RUNNABLE,
    TASK_RUNNING,
    TASK_PARKING,      /* switching out to wait */
    TASK_PARKED,
    TASK_WAKE_PENDING, /* woken before it finished switching out */
    TASK_YIELDING,
    TASK_DONE,
};

struct AsterTask {
    void* sp;
    uint8_t* stack; /* the whole mapping, guard page first */
    size_t stack_size;
    _Atomic int state;
    AsterOwnedClosure fn;
    pthread_mutex_t mu; /* guards done, taken and joiner */
    bool done;
    bool taken;
    void* result_slot;
    const AsterTypeInfo* result_ti;
    AsterParker* joiner;
    atomic_int refs; /* the running task and its handle */
    struct AsterTask* next;
#if ASTER_TSAN
    void* tsan_fiber;
#endif
#if ASTER_ASAN
    void* asan_fake_stack;
#endif
};

enum { LOCAL_QUEUE = 256 };

struct AsterWorker {
    void* sp;
    /* Its run queue (see "Scheduling" below): a ring that only this worker puts into, at tail, and that it and thieves
       take from, at head; and runnext, the task to run next here, spawned or woken by the task running here. */
    _Atomic uint32_t head;
    _Atomic uint32_t tail;
    _Atomic(AsterTask*) runq[LOCAL_QUEUE];
    _Atomic(AsterTask*) runnext;
    bool spinning;              /* out of work and looking for some; only this worker reads and writes it */
    uint32_t tick;              /* tasks run so far, for the fairness check of the global queue */
    _Atomic uint32_t schedtick; /* the same, for the timer thread to notice a worker stuck in one task */
    uint32_t seen_tick;         /* the timer thread's, under timer_mu */
    int64_t seen_since;
    uint64_t rand;
    pthread_mutex_t sleep_mu; /* an idle worker sleeps on sleep_cv until woken is set */
    pthread_cond_t sleep_cv;
    bool woken;
    struct AsterWorker* next_idle; /* in idle_workers, under sched_mu */
#if ASTER_TSAN
    void* tsan_fiber;
#endif
#if ASTER_ASAN
    const void* stack_bottom;
    size_t stack_size;
    void* asan_fake_stack;
#endif
};

static void task_release(AsterTask* t);

#if ASTER_TASK_SWITCH

/* --- Switching stacks ---
   aster_ctx_switch(save, to) pushes the callee-saved registers, stores the stack pointer in *save, loads `to`, pops the
   registers saved there and returns into that context. A new task's stack is laid out as if it had called
   aster_ctx_switch, returning into aster_task_trampoline with the task in a callee-saved register. */

void aster_ctx_switch(void** save, void* to);
void aster_task_trampoline(void);

#if defined(__APPLE__)
#define ASM_SYM(name) "_" #name
#else
#define ASM_SYM(name) #name
#endif

#if defined(__aarch64__)
__asm__(".text\n"
        ".p2align 2\n"
        ".globl " ASM_SYM(aster_ctx_switch) "\n" ASM_SYM(aster_ctx_switch) ":\n"
        "    sub sp, sp, #176\n"
        "    stp x19, x20, [sp, #0]\n"
        "    stp x21, x22, [sp, #16]\n"
        "    stp x23, x24, [sp, #32]\n"
        "    stp x25, x26, [sp, #48]\n"
        "    stp x27, x28, [sp, #64]\n"
        "    stp x29, x30, [sp, #80]\n"
        "    stp d8, d9, [sp, #96]\n"
        "    stp d10, d11, [sp, #112]\n"
        "    stp d12, d13, [sp, #128]\n"
        "    stp d14, d15, [sp, #144]\n"
        "    mov x2, sp\n"
        "    str x2, [x0]\n"
        "    mov sp, x1\n"
        "    ldp x19, x20, [sp, #0]\n"
        "    ldp x21, x22, [sp, #16]\n"
        "    ldp x23, x24, [sp, #32]\n"
        "    ldp x25, x26, [sp, #48]\n"
        "    ldp x27, x28, [sp, #64]\n"
        "    ldp x29, x30, [sp, #80]\n"
        "    ldp d8, d9, [sp, #96]\n"
        "    ldp d10, d11, [sp, #112]\n"
        "    ldp d12, d13, [sp, #128]\n"
        "    ldp d14, d15, [sp, #144]\n"
        "    add sp, sp, #176\n"
        "    ret\n"
        ".globl " ASM_SYM(aster_task_trampoline) "\n" ASM_SYM(aster_task_trampoline) ":\n"
        "    mov x0, x19\n"
        "    bl " ASM_SYM(aster_task_main) "\n"
        "    brk #0\n");

enum { FRAME_SIZE = 176 };

static void* initial_frame(uint8_t* top, AsterTask* t) {
    uint64_t* f = (uint64_t*)(top - FRAME_SIZE);
    memset(f, 0, FRAME_SIZE);
    f[0] = (uint64_t)(uintptr_t)t;                         /* x19 */
    f[11] = (uint64_t)(uintptr_t)aster_task_trampoline; /* x30 */
    return f;
}
#else /* x86-64, System V */
__asm__(".text\n"
        ".globl " ASM_SYM(aster_ctx_switch) "\n" ASM_SYM(aster_ctx_switch) ":\n"
        "    pushq %rbp\n"
        "    pushq %rbx\n"
        "    pushq %r12\n"
        "    pushq %r13\n"
        "    pushq %r14\n"
        "    pushq %r15\n"
        "    subq $8, %rsp\n"
        "    stmxcsr (%rsp)\n"
        "    fnstcw 4(%rsp)\n"
        "    movq %rsp, (%rdi)\n"
        "    movq %rsi, %rsp\n"
        "    ldmxcsr (%rsp)\n"
        "    fldcw 4(%rsp)\n"
        "    addq $8, %rsp\n"
        "    popq %r15\n"
        "    popq %r14\n"
        "    popq %r13\n"
        "    popq %r12\n"
        "    popq %rbx\n"
        "    popq %rbp\n"
        "    ret\n"
        ".globl " ASM_SYM(aster_task_trampoline) "\n" ASM_SYM(aster_task_trampoline) ":\n"
        "    movq %rbx, %rdi\n"
        "    call " ASM_SYM(aster_task_main) "\n"
        "    ud2\n");

enum { FRAME_SIZE = 64 };

static void* initial_frame(uint8_t* top, AsterTask* t) {
    uint64_t* f = (uint64_t*)(top - FRAME_SIZE);
    memset(f, 0, FRAME_SIZE);
    f[0] = 0x1F80 | ((uint64_t)0x037F << 32);              /* MXCSR, x87 control word: their defaults */
    f[5] = (uint64_t)(uintptr_t)t;                         /* rbx */
    f[7] = (uint64_t)(uintptr_t)aster_task_trampoline; /* return address */
    return f;
}
#endif

/* --- Stacks: reserved address space with a guard page below, reused through a pool --- */

enum { STACK_SIZE = 512 * 1024, STACK_POOL_MAX = 256 };

static pthread_mutex_t stack_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t* stack_pool[STACK_POOL_MAX];
static size_t stack_pool_len;

static size_t page_size(void) {
    static _Atomic size_t ps; /* any thread may be first: they all store the same value */
    size_t v = atomic_load_explicit(&ps, memory_order_relaxed);
    if (!v) {
        v = (size_t)sysconf(_SC_PAGESIZE);
        atomic_store_explicit(&ps, v, memory_order_relaxed);
    }
    return v;
}

static uint8_t* stack_get(void) {
    pthread_mutex_lock(&stack_pool_mu);
    if (stack_pool_len > 0) {
        uint8_t* s = stack_pool[--stack_pool_len];
        pthread_mutex_unlock(&stack_pool_mu);
        return s;
    }
    pthread_mutex_unlock(&stack_pool_mu);
    void* m = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) {
        aster_panic("out of memory for a task stack", __FILE__, __LINE__);
    }
    if (mprotect(m, page_size(), PROT_NONE) != 0) { /* without its guard page, an overflow would corrupt memory */
        aster_panic("could not protect a task stack's guard page", __FILE__, __LINE__);
    }
    return (uint8_t*)m;
}

static void stack_put(uint8_t* s) {
#if ASTER_ASAN
    /* aster_task_main switches out without returning, leaving ASan stack redzones poisoned on the recycled mapping. */
    __asan_unpoison_memory_region(s + page_size(), STACK_SIZE - page_size());
#endif
    pthread_mutex_lock(&stack_pool_mu);
    if (stack_pool_len < STACK_POOL_MAX) {
        stack_pool[stack_pool_len++] = s;
        s = NULL;
    }
    pthread_mutex_unlock(&stack_pool_mu);
    if (s) {
        munmap(s, STACK_SIZE);
    }
}

/* --- Scheduling: a run queue per worker, with work stealing ---

   Ported from Go's scheduler, src/runtime/proc.go: runqput, runqputslow, runqget, runqgrab and runqsteal for the
   per-worker queues; globrunqgetbatch and findRunnable for where a worker looks for work; wakep, resetspinning and the
   "Worker thread parking/unparking" protocol for when a sleeping worker is woken. Those
   parts are Copyright 2014 The Go Authors, under a BSD-style license (https://go.dev/LICENSE).

   In short: a task made runnable by a task goes on its worker's own queue, and one made runnable by a plain thread
   (main, the poller, the timer thread) on the global queue. A worker runs its runnext, then its queue, then takes a
   batch from the global queue, then steals half of another worker's queue. Whoever makes a task runnable wakes a
   sleeping worker only if no worker is already looking for work (spinning); the last spinning worker to find some
   wakes another. A spinning worker about to sleep stops counting as spinning first and then checks every queue again,
   so that work submitted in between is never left with every worker asleep. */

enum { MAX_WORKERS = 1024, FAIRNESS_TICK = 61, SPIN_TRIES = 1, STUCK_MS = 10 };

static pthread_mutex_t sched_mu = PTHREAD_MUTEX_INITIALIZER; /* the global queue and the idle list */
static AsterTask* glob_head;
static AsterTask* glob_tail;
static atomic_int glob_len;
static AsterWorker* idle_workers;
static atomic_int n_idle;
static atomic_int n_spinning;
static _Atomic(AsterWorker*) all_workers[MAX_WORKERS]; /* NULL until the worker has stored itself */
static atomic_int n_workers;
static pthread_once_t workers_once = PTHREAD_ONCE_INIT;

static inline void cpu_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__)
    __asm__ volatile("pause");
#endif
}

static uint32_t next_rand(AsterWorker* w) { /* xorshift64 */
    w->rand ^= w->rand << 13;
    w->rand ^= w->rand >> 7;
    w->rand ^= w->rand << 17;
    return (uint32_t)(w->rand >> 32);
}

/* The global queue, under sched_mu. */
static void glob_put_locked(AsterTask* t) {
    t->next = NULL;
    if (glob_tail) {
        glob_tail->next = t;
    } else {
        glob_head = t;
    }
    glob_tail = t;
    atomic_fetch_add(&glob_len, 1);
}

static AsterTask* glob_take_locked(void) {
    AsterTask* t = glob_head;
    if (t) {
        glob_head = t->next;
        if (!glob_head) {
            glob_tail = NULL;
        }
        atomic_fetch_sub(&glob_len, 1);
    }
    return t;
}

static void wake_timer_if_asleep(void);

/* Wakes a sleeping worker to look for work, unless one is looking already (wakep). It starts out spinning. */
static void wake_idle_worker(void) {
    /* Pairs with the fence in find_work: either a worker going to sleep sees the work just submitted, or this sees
       that it stopped spinning. */
    atomic_thread_fence(memory_order_seq_cst);
    int zero = 0;
    if (atomic_load(&n_spinning) != 0 || !atomic_compare_exchange_strong(&n_spinning, &zero, 1)) {
        return;
    }
    aster_spin_lock(&sched_mu);
    AsterWorker* w = idle_workers;
    if (w) {
        idle_workers = w->next_idle;
        atomic_fetch_sub(&n_idle, 1);
    }
    pthread_mutex_unlock(&sched_mu);
    if (!w) {
        atomic_fetch_sub(&n_spinning, 1);
        return;
    }
    pthread_mutex_lock(&w->sleep_mu);
    w->woken = true;
    pthread_cond_signal(&w->sleep_cv);
    pthread_mutex_unlock(&w->sleep_mu);
    wake_timer_if_asleep();
}

/* Makes t runnable from a plain thread, or from anywhere for the global queue (yield). */
static void ready_global(AsterTask* t) {
    atomic_store(&t->state, TASK_RUNNABLE);
    aster_spin_lock(&sched_mu);
    glob_put_locked(t);
    pthread_mutex_unlock(&sched_mu);
    wake_idle_worker();
}

/* Moves half of w's full queue, and t, to the global queue (runqputslow). False if thieves took some meanwhile. */
static bool local_put_slow(AsterWorker* w, AsterTask* t, uint32_t h, uint32_t tl) {
    AsterTask* batch[LOCAL_QUEUE / 2 + 1];
    uint32_t n = (tl - h) / 2;
    for (uint32_t i = 0; i < n; i++) {
        batch[i] = atomic_load_explicit(&w->runq[(h + i) % LOCAL_QUEUE], memory_order_relaxed);
    }
    if (!atomic_compare_exchange_strong_explicit(&w->head, &h, h + n, memory_order_release, memory_order_relaxed)) {
        return false;
    }
    batch[n] = t;
    aster_spin_lock(&sched_mu);
    for (uint32_t i = 0; i <= n; i++) {
        glob_put_locked(batch[i]);
    }
    pthread_mutex_unlock(&sched_mu);
    return true;
}

/* Puts t on w's own queue, or in its runnext slot (runqput). Only w's thread calls it. */
static void local_put(AsterWorker* w, AsterTask* t, bool next) {
    atomic_store(&t->state, TASK_RUNNABLE);
    if (next) {
        t = atomic_exchange(&w->runnext, t); /* the task it displaces goes on the queue */
        if (!t) {
            return;
        }
    }
    for (;;) {
        uint32_t h = atomic_load_explicit(&w->head, memory_order_acquire); /* synchronizes with thieves */
        uint32_t tl = atomic_load_explicit(&w->tail, memory_order_relaxed);
        if (tl - h < LOCAL_QUEUE) {
            atomic_store_explicit(&w->runq[tl % LOCAL_QUEUE], t, memory_order_relaxed);
            atomic_store_explicit(&w->tail, tl + 1, memory_order_release); /* publishes the slot */
            return;
        }
        if (local_put_slow(w, t, h, tl)) {
            return;
        }
    }
}

/* Takes the next task from w's own queue (runqget). Only w's thread calls it. */
static AsterTask* local_get(AsterWorker* w) {
    AsterTask* next = atomic_load(&w->runnext);
    /* Only w sets runnext to a task, so if this fails a thief took it, and there is no point trying again. */
    if (next && atomic_compare_exchange_strong(&w->runnext, &next, NULL)) {
        return next;
    }
    for (;;) {
        uint32_t h = atomic_load_explicit(&w->head, memory_order_acquire);
        uint32_t tl = atomic_load_explicit(&w->tail, memory_order_relaxed);
        if (tl == h) {
            return NULL;
        }
        AsterTask* t = atomic_load_explicit(&w->runq[h % LOCAL_QUEUE], memory_order_relaxed);
        if (atomic_compare_exchange_weak_explicit(&w->head, &h, h + 1, memory_order_release, memory_order_relaxed)) {
            return t;
        }
    }
}

/* Takes half of v's queue into batch, or, with steal_next and the queue empty, its runnext (runqgrab). Any thread. */
static uint32_t local_grab(AsterWorker* v, AsterTask** batch, bool steal_next) {
    for (;;) {
        uint32_t h = atomic_load_explicit(&v->head, memory_order_acquire);
        uint32_t tl = atomic_load_explicit(&v->tail, memory_order_acquire); /* synchronizes with the owner */
        uint32_t n = tl - h;
        n = n - n / 2;
        if (n == 0) {
            AsterTask* next = steal_next ? atomic_load(&v->runnext) : NULL;
            if (!next) {
                return 0;
            }
            /* v probably woke it and is about to switch to it: give v a moment rather than move it to another
               worker, as Go does (usleep(3) in runqgrab). A spin of 200 pauses instead let thieves take most such
               tasks in the pipeline benchmark (23,000 of them, each waking a sleeping worker), spreading a chain of
               tasks that pass values to each other across every core. */
            usleep(3);
            if (!atomic_compare_exchange_strong(&v->runnext, &next, NULL)) {
                continue;
            }
            batch[0] = next;
            return 1;
        }
        if (n > LOCAL_QUEUE / 2) { /* read h and tl at different times */
            continue;
        }
        for (uint32_t i = 0; i < n; i++) {
            batch[i] = atomic_load_explicit(&v->runq[(h + i) % LOCAL_QUEUE], memory_order_relaxed);
        }
        if (atomic_compare_exchange_strong_explicit(&v->head, &h, h + n, memory_order_release, memory_order_relaxed)) {
            return n;
        }
    }
}

/* Steals from another worker: four passes in a random order, the last also taking runnext (stealWork). */
static AsterTask* steal_work(AsterWorker* w) {
    int n = atomic_load(&n_workers);
    AsterTask* batch[LOCAL_QUEUE / 2];
    for (int pass = 0; pass < 4; pass++) {
        uint32_t start = next_rand(w);
        for (int k = 0; k < n; k++) {
            AsterWorker* v = atomic_load(&all_workers[(start + (uint32_t)k) % (uint32_t)n]);
            if (!v || v == w) {
                continue;
            }
            uint32_t got = local_grab(v, batch, pass == 3);
            if (got) {
                for (uint32_t i = 1; i < got; i++) {
                    local_put(w, batch[i], false);
                }
                return batch[0];
            }
        }
    }
    return NULL;
}

/* Takes one task to run and a batch for w's queue from the global queue: a fair share, len / workers + 1. */
static AsterTask* glob_get_batch(AsterWorker* w) {
    if (atomic_load(&glob_len) == 0) {
        return NULL;
    }
    AsterTask* rest[LOCAL_QUEUE / 2];
    int n = 0;
    aster_spin_lock(&sched_mu);
    AsterTask* t = glob_take_locked();
    if (t) {
        int len = atomic_load(&glob_len);
        int want = len / atomic_load(&n_workers) + 1;
        if (want > len) {
            want = len;
        }
        if (want > LOCAL_QUEUE / 2) {
            want = LOCAL_QUEUE / 2;
        }
        while (n < want) {
            rest[n++] = glob_take_locked();
        }
    }
    pthread_mutex_unlock(&sched_mu);
    for (int i = 0; i < n; i++) {
        local_put(w, rest[i], false);
    }
    return t;
}

/* Whether any queue holds a task. */
static bool any_queued(void) {
    if (atomic_load(&glob_len) > 0) {
        return true;
    }
    int n = atomic_load(&n_workers);
    for (int i = 0; i < n; i++) {
        AsterWorker* v = atomic_load(&all_workers[i]);
        if (v && (atomic_load(&v->tail) != atomic_load(&v->head) || atomic_load(&v->runnext))) {
            return true;
        }
    }
    return false;
}

static bool idle_remove_locked(AsterWorker* w) {
    for (AsterWorker** p = &idle_workers; *p; p = &(*p)->next_idle) {
        if (*p == w) {
            *p = w->next_idle;
            atomic_fetch_sub(&n_idle, 1);
            return true;
        }
    }
    return false;
}

/* The next task for w to run, sleeping until there is one (findRunnable). */
static AsterTask* find_work(AsterWorker* w) {
    for (;;) {
        AsterTask* t;
        if (w->tick % FAIRNESS_TICK == 0 && atomic_load(&glob_len) > 0) {
            aster_spin_lock(&sched_mu);
            t = glob_take_locked();
            pthread_mutex_unlock(&sched_mu);
            if (t) {
                return t;
            }
        }
        if ((t = local_get(w)) || (t = glob_get_batch(w))) {
            return t;
        }
        /* Look elsewhere, if fewer than half the busy workers already are. */
        int busy = atomic_load(&n_workers) - atomic_load(&n_idle);
        if (w->spinning || 2 * atomic_load(&n_spinning) < busy) {
            if (!w->spinning) {
                w->spinning = true;
                atomic_fetch_add(&n_spinning, 1);
            }
            for (int i = 0; i < SPIN_TRIES; i++) {
                if ((t = steal_work(w)) || (t = glob_get_batch(w))) {
                    return t;
                }
                for (int k = 0; k < 50; k++) {
                    cpu_relax();
                }
            }
        }
        /* Nothing anywhere: go idle. */
        aster_spin_lock(&sched_mu);
        if ((t = glob_take_locked())) {
            pthread_mutex_unlock(&sched_mu);
            return t;
        }
        w->next_idle = idle_workers;
        idle_workers = w;
        atomic_fetch_add(&n_idle, 1);
        pthread_mutex_unlock(&sched_mu);
        if (w->spinning) {
            w->spinning = false;
            atomic_fetch_sub(&n_spinning, 1);
            atomic_thread_fence(memory_order_seq_cst); /* pairs with wake_idle_worker's */
            if (any_queued()) {
                aster_spin_lock(&sched_mu);
                bool still_idle = idle_remove_locked(w);
                pthread_mutex_unlock(&sched_mu);
                if (still_idle) {
                    w->spinning = true;
                    atomic_fetch_add(&n_spinning, 1);
                    continue;
                }
                /* A waker took w off the list and is about to wake it: sleep, which returns at once. */
            }
        }
        pthread_mutex_lock(&w->sleep_mu);
        while (!w->woken) {
            pthread_cond_wait(&w->sleep_cv, &w->sleep_mu);
        }
        w->woken = false;
        pthread_mutex_unlock(&w->sleep_mu);
        w->spinning = true; /* the waker counted it in n_spinning */
    }
}

/* Makes t runnable: on the running worker's own queue when a task does it, else on the global queue. */
static void ready(AsterTask* t, bool next) {
    AsterWorker* w = current_task() ? current_worker() : NULL;
    if (w) {
        local_put(w, t, next);
        wake_idle_worker();
    } else {
        ready_global(t);
    }
}

/* Switches from the worker into t, and back when t finishes or waits. */
static void run_task(AsterWorker* w, AsterTask* t) {
    tls_task = t;
    atomic_store(&t->state, TASK_RUNNING);
#if ASTER_TSAN
    __tsan_switch_to_fiber(t->tsan_fiber, 0);
#endif
#if ASTER_ASAN
    __sanitizer_start_switch_fiber(&w->asan_fake_stack, t->stack + page_size(), STACK_SIZE - page_size());
#endif
    aster_ctx_switch(&w->sp, t->sp);
#if ASTER_ASAN
    __sanitizer_finish_switch_fiber(w->asan_fake_stack, NULL, NULL);
#endif
    tls_task = NULL;
    switch (atomic_load(&t->state)) {
    case TASK_DONE:
#if ASTER_TSAN
        __tsan_destroy_fiber(t->tsan_fiber);
#endif
        stack_put(t->stack);
        t->stack = NULL;
        task_release(t);
        break;
    case TASK_YIELDING: /* behind everything else, as Go's Gosched */
        ready_global(t);
        break;
    case TASK_WAKE_PENDING: /* woken after it unlocked and before it had switched out */
        local_put(w, t, false);
        wake_idle_worker();
        break;
    case TASK_PARKING: {
        int parking = TASK_PARKING;
        if (!atomic_compare_exchange_strong(&t->state, &parking, TASK_PARKED)) {
            local_put(w, t, false); /* woken while it was switching out */
            wake_idle_worker();
        }
        break;
    }
    default:
        aster_panic("task switched out in an unexpected state", __FILE__, __LINE__);
    }
}

static bool workers_active(void) {
    int nw = atomic_load(&n_workers);
    return nw > 0 && (atomic_load(&n_idle) < nw || atomic_load(&glob_len) > 0);
}

/* Called by the timer thread every STUCK_MS: a worker that has run one task all that time, say in a blocking C call,
   while tasks wait in its queue, gets a spinning worker to steal them (Go's sysmon takes the queue instead). */
static void rescue_stuck_workers(int64_t now) {
    int n = atomic_load(&n_workers);
    for (int i = 0; i < n; i++) {
        AsterWorker* w = atomic_load(&all_workers[i]);
        if (!w) {
            continue;
        }
        uint32_t tick = atomic_load(&w->schedtick);
        if (tick != w->seen_tick) {
            w->seen_tick = tick;
            w->seen_since = now;
            continue;
        }
        bool queued = atomic_load(&w->tail) != atomic_load(&w->head) || atomic_load(&w->runnext);
        if (queued && now - w->seen_since >= STUCK_MS) {
            wake_idle_worker();
        }
    }
}

static void* worker_main(void* arg) {
    AsterWorker* w = (AsterWorker*)arg;
#if ASTER_TSAN
    w->tsan_fiber = __tsan_get_current_fiber();
#endif
    tls_worker = w;
    for (;;) {
        AsterTask* t = find_work(w);
        if (w->spinning) { /* found work: let another worker look for more (resetspinning) */
            w->spinning = false;
            atomic_fetch_sub(&n_spinning, 1);
            wake_idle_worker();
        }
        w->tick++;
        atomic_store_explicit(&w->schedtick, w->tick, memory_order_relaxed);
        run_task(w, t);
    }
    return NULL;
}

static void start_timer_once(void);
static const AsterParkerOps task_parker_ops;

static void start_workers(void) {
    aster_parker_register(&task_parker_ops);
    start_timer_once();
    int n = aster_cpu_count();
    if (n > MAX_WORKERS) {
        n = MAX_WORKERS;
    }
    for (int i = 0; i < n; i++) {
        /* Allocated, not on the worker's own stack, since workers find each other through all_workers. */
        AsterWorker* w = (AsterWorker*)aster_alloc(sizeof(AsterWorker));
        memset(w, 0, sizeof *w);
        w->rand = 0x9E3779B97F4A7C15ull * (uint64_t)(i + 1);
        pthread_mutex_init(&w->sleep_mu, NULL);
        pthread_cond_init(&w->sleep_cv, NULL);
        atomic_store(&all_workers[i], w);
        atomic_fetch_add(&n_workers, 1);
        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&tid, &attr, worker_main, w) != 0) {
            aster_panic("could not start the task workers", __FILE__, __LINE__);
        }
        pthread_attr_destroy(&attr);
    }
}

/* Leaves the running task for its worker, in the state the caller has set. */
static void switch_to_worker(AsterTask* t) {
    AsterWorker* w = current_worker();
#if ASTER_TSAN
    __tsan_switch_to_fiber(w->tsan_fiber, 0);
#endif
#if ASTER_ASAN
    /* A finished task never comes back: NULL tells ASan to drop its fake stack. */
    bool done = atomic_load(&t->state) == TASK_DONE;
    __sanitizer_start_switch_fiber(done ? NULL : &t->asan_fake_stack, w->stack_bottom, w->stack_size);
#endif
    aster_ctx_switch(&t->sp, w->sp);
#if ASTER_ASAN
    AsterWorker* now = current_worker(); /* maybe another worker than before */
    __sanitizer_finish_switch_fiber(t->asan_fake_stack, &now->stack_bottom, &now->stack_size);
#endif
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((used))
#endif
void aster_task_main(AsterTask* t);

void aster_task_main(AsterTask* t) {
#if ASTER_ASAN
    AsterWorker* w = current_worker();
    __sanitizer_finish_switch_fiber(NULL, &w->stack_bottom, &w->stack_size);
#endif
    ((void (*)(void*, void*))t->fn.fn)(t->fn.env, t->result_slot);
    aster_owned_fn_called(&t->fn); /* before done: whatever f still held is dropped once join returns */
    pthread_mutex_lock(&t->mu);
    t->done = true;
    if (t->joiner) {
        aster_unpark(t->joiner);
    }
    pthread_mutex_unlock(&t->mu);
    atomic_store(&t->state, TASK_DONE);
    switch_to_worker(t);
    __builtin_unreachable();
}

#endif /* ASTER_TASK_SWITCH */

static bool wake(AsterParker* p, bool timeout);

/* --- Timers: parked tasks with a deadline, in deadline order --- */

static pthread_mutex_t timer_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t timer_cv;
static AsterParker* timers;
static pthread_once_t timer_once = PTHREAD_ONCE_INIT;
#if ASTER_TASK_SWITCH
static atomic_bool timer_asleep;

static void wake_timer_if_asleep(void) {
    if (atomic_load_explicit(&timer_asleep, memory_order_seq_cst)) {
        pthread_mutex_lock(&timer_mu);
        if (atomic_load_explicit(&timer_asleep, memory_order_relaxed)) {
            atomic_store_explicit(&timer_asleep, false, memory_order_relaxed);
            pthread_cond_signal(&timer_cv);
        }
        pthread_mutex_unlock(&timer_mu);
    }
}
#endif

static void* timer_main(void* arg) {
    (void)arg;
    pthread_mutex_lock(&timer_mu);
    for (;;) {
        int64_t now = aster_now_ms();
        if (timers && timers->deadline <= now) {
            AsterParker* p = timers;
            timers = p->timer_next;
            p->in_timer = false;
            wake(p, true);
            continue;
        }
#if ASTER_TASK_SWITCH
        rescue_stuck_workers(now);
        if (!timers && !workers_active()) {
            atomic_store_explicit(&timer_asleep, true, memory_order_seq_cst);
            if (!timers && !workers_active()) {
                pthread_cond_wait(&timer_cv, &timer_mu);
                atomic_store_explicit(&timer_asleep, false, memory_order_relaxed);
                continue;
            }
            atomic_store_explicit(&timer_asleep, false, memory_order_relaxed);
        }
        int64_t left = STUCK_MS;
        if (timers && timers->deadline - now < left) {
            left = timers->deadline - now;
        }
#else
        if (!timers) {
            pthread_cond_wait(&timer_cv, &timer_mu);
            continue;
        }
        int64_t left = timers->deadline - now;
#endif
        aster_cond_timedwait_ms(&timer_cv, &timer_mu, left);
    }
    return NULL;
}

static void start_timer(void) {
    aster_cond_init_monotonic(&timer_cv);
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, timer_main, NULL) != 0) {
        aster_panic("could not start the timer thread", __FILE__, __LINE__);
    }
    pthread_attr_destroy(&attr);
}

static void start_timer_once(void) {
    pthread_once(&timer_once, start_timer);
}

static void timer_add(AsterParker* p) {
    start_timer_once();
    pthread_mutex_lock(&timer_mu);
    AsterParker** at = &timers;
    while (*at && (*at)->deadline <= p->deadline) {
        at = &(*at)->timer_next;
    }
    p->timer_next = *at;
    *at = p;
    p->in_timer = true;
    if (timers == p) {
        pthread_cond_signal(&timer_cv);
    }
    pthread_mutex_unlock(&timer_mu);
}

static void timer_remove(AsterParker* p) {
    pthread_mutex_lock(&timer_mu);
    if (p->in_timer) {
        for (AsterParker** at = &timers; *at; at = &(*at)->timer_next) {
            if (*at == p) {
                *at = p->timer_next;
                break;
            }
        }
        p->in_timer = false;
    }
    pthread_mutex_unlock(&timer_mu);
}

/* --- Task Parker callbacks (registered with runtime/core.c) --- */

/* Wakes a task parker if nobody has yet, recording whether it was its timeout. */
static bool wake(AsterParker* p, bool timeout) {
#if ASTER_TASK_SWITCH
    int zero = 0;
    if (!atomic_compare_exchange_strong(&p->woken, &zero, 1)) {
        return false;
    }
    p->timed_out = timeout; /* before the task can run and read it */
    AsterTask* t = p->task;
    for (;;) {
        int s = atomic_load(&t->state);
        if (s == TASK_PARKED) {
            if (atomic_compare_exchange_strong(&t->state, &s, TASK_RUNNABLE)) {
                ready(t, true);
                return true;
            }
        } else if (s == TASK_RUNNING || s == TASK_PARKING) {
            if (atomic_compare_exchange_strong(&t->state, &s, TASK_WAKE_PENDING)) {
                return true; /* still running or switching out: it, or its worker, sees this */
            }
        } else {
            aster_panic("unparked a task in an unexpected state", __FILE__, __LINE__);
        }
    }
#else
    (void)p;
    (void)timeout;
    return false;
#endif
}

static bool task_unpark(AsterParker* p) {
    return wake(p, false);
}

static bool task_park(AsterParker* p, pthread_mutex_t* held, int64_t deadline) {
#if ASTER_TASK_SWITCH
    AsterTask* t = p->task;
    if (deadline >= 0) {
        p->deadline = deadline;
        timer_add(p);
    }
    int running = TASK_RUNNING;
    if (atomic_compare_exchange_strong(&t->state, &running, TASK_PARKING)) {
        /* Unlocked here, on the task's own stack, so sanitizers see the same thread lock and unlock it. A wakeup from
           now on finds TASK_PARKING and leaves TASK_WAKE_PENDING, which its worker sees once it has switched out. */
        if (held) {
            pthread_mutex_unlock(held);
        }
        switch_to_worker(t);
    } else {
        /* Woken before it could park. */
        atomic_store(&t->state, TASK_RUNNING);
        if (held) {
            pthread_mutex_unlock(held);
        }
    }
    if (deadline >= 0) {
        timer_remove(p);
    }
    return !p->timed_out;
#else
    (void)p;
    (void)held;
    (void)deadline;
    return false;
#endif
}

#if ASTER_TASK_SWITCH
static const AsterParkerOps task_parker_ops = {
    .current_task = current_task,
    .park_task = task_park,
    .unpark_task = task_unpark,
};
#endif

/* --- What @aster/task calls --- */

static void task_release(AsterTask* t) {
    if (atomic_fetch_sub(&t->refs, 1) == 1) {
        if (!t->taken && t->result_slot && t->result_ti) {
            aster_drop_any(t->result_ti, t->result_slot);
        }
        free(t->result_slot);
        pthread_mutex_destroy(&t->mu);
        free(t);
    }
}

#if !ASTER_TASK_SWITCH
/* With no way to switch stacks here, a task is a thread (D12). */
static void* task_thread_main(void* arg) {
    AsterTask* t = (AsterTask*)arg;
    ((void (*)(void*, void*))t->fn.fn)(t->fn.env, t->result_slot);
    aster_owned_fn_called(&t->fn); /* before done: whatever f still held is dropped once join returns */
    pthread_mutex_lock(&t->mu);
    t->done = true;
    if (t->joiner) {
        aster_unpark(t->joiner);
    }
    pthread_mutex_unlock(&t->mu);
    task_release(t);
    return NULL;
}
#endif

void* aster_task_spawn_any(void* f_ptr, void* slot, void* ti) {
    AsterTask* t = (AsterTask*)aster_alloc(sizeof(AsterTask));
    memset(t, 0, sizeof *t);
    memcpy(&t->fn, f_ptr, sizeof(AsterOwnedClosure));
    t->result_slot = slot;
    t->result_ti = aster_type_keep((const AsterTypeInfo*)ti); /* the task may outlive the caller */
    pthread_mutex_init(&t->mu, NULL);
    atomic_init(&t->refs, 2);
#if ASTER_TASK_SWITCH
    pthread_once(&workers_once, start_workers);
    t->stack = stack_get();
    t->stack_size = STACK_SIZE;
    uint8_t* top = (uint8_t*)(((uintptr_t)(t->stack + STACK_SIZE)) & ~(uintptr_t)15);
    t->sp = initial_frame(top, t);
#if ASTER_TSAN
    t->tsan_fiber = __tsan_create_fiber(0);
#endif
    ready(t, true);
#else
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, task_thread_main, t) != 0) {
        aster_panic("could not start a task: here every task is an OS thread, and the system allows no more", __FILE__,
                    __LINE__);
    }
    pthread_attr_destroy(&attr);
#endif
    return t;
}

void aster_task_join_any(void* raw) {
    AsterTask* t = (AsterTask*)raw;
    pthread_mutex_lock(&t->mu);
    if (!t->done) {
        AsterParker p;
        aster_parker_init(&p);
        t->joiner = &p;
        aster_park(&p, &t->mu, -1);
        pthread_mutex_lock(&t->mu);
        t->joiner = NULL;
        aster_parker_destroy(&p);
    }
    t->taken = true;
    pthread_mutex_unlock(&t->mu);
}

void aster_task_release(void* raw) {
    task_release((AsterTask*)raw);
}

void aster_task_sleep_ms(int64_t ms) {
    int64_t now = aster_now_ms();
    int64_t deadline = now;
    if (ms > 0) {
        deadline = ms > INT64_MAX - now ? INT64_MAX : now + ms;
    }
    AsterParker p;
    aster_parker_init(&p);
    aster_park(&p, NULL, deadline);
    aster_parker_destroy(&p);
}

void aster_task_yield(void) {
#if ASTER_TASK_SWITCH
    AsterTask* t = current_task();
    if (t) {
        atomic_store(&t->state, TASK_YIELDING);
        switch_to_worker(t);
        return;
    }
#endif
    sched_yield();
}

static void aster_call_scoped(AsterClosure c) {
    ((void (*)(void*, void*))c.fn)(c.env, NULL);
}

#if ASTER_TASK_SWITCH
static void join_task_trampoline(void* env, void* out_ret) {
    (void)out_ret;
    aster_call_scoped(*(AsterClosure*)env);
}
#else
static void* aster_join_entry(void* p) {
    aster_call_scoped(*(AsterClosure*)p);
    return NULL;
}
#endif

void aster_task_join_both(AsterClosure f, AsterClosure g) {
#if ASTER_TASK_SWITCH
    int cap = aster_cpu_count() * 4;
    if (atomic_fetch_add(&aster_join_threads, 1) >= cap) {
        atomic_fetch_sub(&aster_join_threads, 1);
        aster_call_scoped(f);
        aster_call_scoped(g);
        return;
    }
    AsterOwnedClosure oc = { (void (*)(void))join_task_trampoline, &g, NULL };
    void* t = aster_task_spawn_any(&oc, NULL, NULL);
    aster_call_scoped(f);
    aster_task_join_any(t);
    aster_task_release(t);
    atomic_fetch_sub(&aster_join_threads, 1);
#else
    pthread_t tid;
    if (atomic_fetch_add(&aster_join_threads, 1) >= aster_cpu_count() ||
        pthread_create(&tid, NULL, aster_join_entry, &g) != 0) {
        atomic_fetch_sub(&aster_join_threads, 1);
        aster_call_scoped(f);
        aster_call_scoped(g);
        return;
    }
    aster_call_scoped(f);
    if (pthread_join(tid, NULL) != 0) {
        aster_panic("pthread_join failed", __FILE__, __LINE__);
    }
    atomic_fetch_sub(&aster_join_threads, 1);
#endif
}
