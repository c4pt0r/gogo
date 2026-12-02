/* mutexprof: an LD_PRELOAD mutex profiler for gogo-server measurements
 * (Linux/glibc; docs/plans/2026-12-02-server-scaling-measurements.md).
 * No runtime code changes: it interposes pthread_mutex_lock/trylock/unlock
 * and pthread_cond_wait/timedwait and counts, per thread, per mutex and per
 * calling site (the return address of the lock call):
 *
 *   acquisitions, contended acquisitions (trylock failed first), time spent
 *   waiting for contended acquisitions, longest wait, and time held (lock
 *   to unlock; a cond wait ends the hold and reacquisition starts a new one).
 *
 * Build: cc -O2 -shared -fPIC -o build/mutexprof.so tools/peerbench/mutexprof/mutexprof.c -ldl -pthread
 * Use:   MUTEXPROF_DIR=/some/dir LD_PRELOAD=build/mutexprof.so gogo-server ...
 * Control (polled every 50 ms): `touch DIR/reset` zeroes every counter;
 * `touch DIR/dump` writes DIR/mutexprof-PID.txt (DIR/mutexprof-PID-exit.txt
 * at exit).
 * Summarize with tools/peerbench/mutexprof/report.py BINARY FILE.
 * MUTEXPROF_HOLD=0 skips hold timing (two clock reads per lock pair).
 *
 * Costs: an uncontended lock pair gains a trylock and two vDSO clock reads
 * (~40-60 ns on the workstation); absolute rates in a profiled run are lower
 * than in a plain run, so compare shares and per-message counts, not
 * throughput. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { SLOTS = 512, HELD = 16 };

typedef struct Entry {
    const void *mutex, *caller;
    uint64_t acquired, contended, wait_ns, max_wait_ns, hold_ns;
} Entry;

typedef struct Held { const void *mutex; Entry *entry; uint64_t at; } Held;

typedef struct Table {
    struct Table *next;
    pid_t tid;
    uint64_t epoch;
    int depth;
    Held held[HELD];
    Entry entries[SLOTS];
    uint64_t overflow;
} Table;

static int (*real_lock)(pthread_mutex_t *);
static int (*real_trylock)(pthread_mutex_t *);
static int (*real_unlock)(pthread_mutex_t *);
static int (*real_cond_wait)(pthread_cond_t *, pthread_mutex_t *);
static int (*real_cond_timedwait)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
static Table *tables;            /* push-only list, CAS */
static uint64_t epoch;           /* bumped by reset */
static int hold_timing = 1;
static const char *dir;
static __thread Table *mine;
static __thread int inside;

static uint64_t now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void resolve(void) {
    if (real_lock) return;
    real_trylock = (int (*)(pthread_mutex_t *))dlsym(RTLD_NEXT, "pthread_mutex_trylock");
    real_unlock = (int (*)(pthread_mutex_t *))dlsym(RTLD_NEXT, "pthread_mutex_unlock");
    real_cond_wait = (int (*)(pthread_cond_t *, pthread_mutex_t *))dlvsym(RTLD_NEXT, "pthread_cond_wait", "GLIBC_2.3.2");
    if (!real_cond_wait) real_cond_wait = (int (*)(pthread_cond_t *, pthread_mutex_t *))dlsym(RTLD_NEXT, "pthread_cond_wait");
    real_cond_timedwait = (int (*)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *))
        dlvsym(RTLD_NEXT, "pthread_cond_timedwait", "GLIBC_2.3.2");
    if (!real_cond_timedwait) real_cond_timedwait = (int (*)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *))
        dlsym(RTLD_NEXT, "pthread_cond_timedwait");
    __atomic_store_n(&real_lock, (int (*)(pthread_mutex_t *))dlsym(RTLD_NEXT, "pthread_mutex_lock"), __ATOMIC_RELEASE);
}

static Table *table(void) {
    if (mine) {
        uint64_t e = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
        if (mine->epoch != e) { /* lazy reset by the owner */
            memset(mine->entries, 0, sizeof mine->entries); mine->overflow = 0; mine->epoch = e;
            for (int i = 0; i < mine->depth; i++) mine->held[i].entry = NULL;
        }
        return mine;
    }
    Table *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->tid = (pid_t)syscall(SYS_gettid);
    t->epoch = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
    Table *head = __atomic_load_n(&tables, __ATOMIC_ACQUIRE);
    do t->next = head; while (!__atomic_compare_exchange_n(&tables, &head, t, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return mine = t;
}

static Entry *entry(Table *t, const void *m, const void *caller) {
    uintptr_t h = ((uintptr_t)m >> 4) * 0x9E3779B97F4A7C15u ^ ((uintptr_t)caller * 0xC2B2AE3D27D4EB4Fu);
    for (unsigned i = 0; i < SLOTS; i++) {
        Entry *e = &t->entries[(h + i) % SLOTS];
        if (e->mutex == m && e->caller == caller) return e;
        if (!e->mutex) { e->mutex = m; e->caller = caller; return e; }
    }
    t->overflow++;
    return NULL;
}

static void acquired(Table *t, pthread_mutex_t *m, const void *caller, int contended, uint64_t wait) {
    Entry *e = entry(t, m, caller);
    if (e) {
        e->acquired++;
        if (contended) { e->contended++; e->wait_ns += wait; if (wait > e->max_wait_ns) e->max_wait_ns = wait; }
    }
    if (t->depth < HELD) t->held[t->depth++] = (Held){m, e, hold_timing ? now_ns() : 0};
}

static void released(Table *t, pthread_mutex_t *m) {
    for (int i = t->depth - 1; i >= 0; i--) {
        if (t->held[i].mutex != m) continue;
        if (hold_timing && t->held[i].entry) t->held[i].entry->hold_ns += now_ns() - t->held[i].at;
        memmove(&t->held[i], &t->held[i + 1], (size_t)(t->depth - i - 1) * sizeof t->held[0]);
        t->depth--;
        return;
    }
}

static int lock_at(pthread_mutex_t *m, const void *caller) {
    resolve();
    if (inside) return real_lock(m);
    inside = 1;
    Table *t = table();
    int rc = real_trylock(m), contended = 0;
    uint64_t wait = 0;
    if (rc == EBUSY) {
        uint64_t t0 = now_ns();
        rc = real_lock(m);
        wait = now_ns() - t0;
        contended = 1;
    }
    if (!rc && t) acquired(t, m, caller, contended, wait);
    inside = 0;
    return rc;
}

int pthread_mutex_lock(pthread_mutex_t *m) { return lock_at(m, __builtin_return_address(0)); }

int pthread_mutex_trylock(pthread_mutex_t *m) {
    resolve();
    int rc = real_trylock(m);
    if (!rc && !inside) {
        inside = 1;
        Table *t = table();
        if (t) acquired(t, m, __builtin_return_address(0), 0, 0);
        inside = 0;
    }
    return rc;
}

int pthread_mutex_unlock(pthread_mutex_t *m) {
    resolve();
    if (!inside && mine) { inside = 1; released(mine, m); inside = 0; }
    return real_unlock(m);
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    resolve();
    void *caller = __builtin_return_address(0);
    if (!inside && mine) { inside = 1; released(mine, m); inside = 0; }
    int rc = real_cond_wait(c, m);
    if (!inside) { inside = 1; Table *t = table(); if (t) acquired(t, m, caller, 0, 0); inside = 0; }
    return rc;
}

int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *at) {
    resolve();
    void *caller = __builtin_return_address(0);
    if (!inside && mine) { inside = 1; released(mine, m); inside = 0; }
    int rc = real_cond_timedwait(c, m, at);
    if (!inside) { inside = 1; Table *t = table(); if (t) acquired(t, m, caller, 0, 0); inside = 0; }
    return rc;
}

static void dump(const char *suffix) {
    if (!dir) return;
    char path[4096], tmp[4200];
    snprintf(path, sizeof path, "%s/mutexprof-%d%s.txt", dir, (int)getpid(), suffix);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    /* Racy read of other threads' counters: fine for statistics. */
    fprintf(f, "# tid comm mutex caller_module caller_offset acquired contended wait_ns max_wait_ns hold_ns\n");
    for (Table *t = __atomic_load_n(&tables, __ATOMIC_ACQUIRE); t; t = t->next) {
        char comm[64] = "?", cp[128];
        snprintf(cp, sizeof cp, "/proc/self/task/%d/comm", (int)t->tid);
        FILE *c = fopen(cp, "r");
        if (c) { if (fgets(comm, sizeof comm, c)) comm[strcspn(comm, "\n")] = 0; fclose(c); }
        else snprintf(comm, sizeof comm, "exited");
        if (t->epoch != __atomic_load_n(&epoch, __ATOMIC_ACQUIRE)) continue; /* not touched since reset */
        for (unsigned i = 0; i < SLOTS; i++) {
            Entry *e = &t->entries[i];
            if (!e->mutex || !e->acquired) continue;
            Dl_info info; const char *mod = "?"; uintptr_t off = (uintptr_t)e->caller;
            if (dladdr(e->caller, &info) && info.dli_fname) { mod = info.dli_fname; off -= (uintptr_t)info.dli_fbase; }
            fprintf(f, "%d %s %p %s 0x%lx %lu %lu %lu %lu %lu\n", (int)t->tid, comm, e->mutex, mod, (unsigned long)off,
                (unsigned long)e->acquired, (unsigned long)e->contended, (unsigned long)e->wait_ns,
                (unsigned long)e->max_wait_ns, (unsigned long)e->hold_ns);
        }
        if (t->overflow) fprintf(f, "# tid %d overflow %lu\n", (int)t->tid, (unsigned long)t->overflow);
    }
    fclose(f);
    rename(tmp, path);
}

static void *control(void *arg) {
    (void)arg;
    char reset[4096], dumpf[4096];
    snprintf(reset, sizeof reset, "%s/reset", dir);
    snprintf(dumpf, sizeof dumpf, "%s/dump", dir);
    for (;;) {
        struct timespec ts = {0, 50 * 1000000};
        nanosleep(&ts, NULL);
        if (!unlink(reset)) __atomic_add_fetch(&epoch, 1, __ATOMIC_ACQ_REL);
        if (!unlink(dumpf)) dump("");
    }
    return NULL;
}

__attribute__((constructor)) static void start(void) {
    resolve();
    dir = getenv("MUTEXPROF_DIR");
    const char *h = getenv("MUTEXPROF_HOLD");
    if (h && *h == '0') hold_timing = 0;
    if (!dir) return;
    sigset_t all, old; sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pthread_t th;
    if (!pthread_create(&th, NULL, control, NULL)) pthread_detach(th);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

/* At exit most threads are gone (comm reads "exited"): a separate file. */
__attribute__((destructor)) static void stop(void) { dump("-exit"); }
