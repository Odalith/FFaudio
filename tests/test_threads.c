/*
 * ffaudio's threads, locks and clocks (lib/threads.h, built into this test): what the rest of the library relies on.
 * Timing checks only bound from below (a busy CI machine may be late, never early).
 */
#include <stdio.h>
#include <stdlib.h>
#include "tc_platform.h"

static int failures = 0;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #expr); failures++; } } while (0)

typedef struct Shared {
    FfMutex *m;
    FfCond *c;
    FfSem *s;
    int value;
    FfAtomic count;
} Shared;

static int add_one(void *arg) {
    Shared *sh = arg;
    for (int i = 0; i < 10000; i++) {
        ffa_mutex_lock(sh->m);
        sh->value++;
        ffa_mutex_unlock(sh->m);
    }
    return 7;
}

static void test_mutex_and_threads(void) {
    Shared sh = { ffa_mutex_create(), NULL, NULL, 0, {0} };
    CHECK(sh.m != NULL);
    FfThread *t[4];
    for (int i = 0; i < 4; i++) CHECK((t[i] = ffa_thread_create(add_one, "add_one", &sh)) != NULL);
    int sum = 0;
    for (int i = 0; i < 4; i++) sum += ffa_thread_join(t[i]);
    CHECK(sum == 28);           // the functions' return values
    CHECK(sh.value == 40000);
    CHECK(ffa_mutex_trylock(sh.m));
    ffa_mutex_unlock(sh.m);
    ffa_mutex_destroy(sh.m);
}

static int hold_briefly(void *arg) {
    Shared *sh = arg;
    ffa_mutex_lock(sh->m);
    ffa_sem_post(sh->s);        // the lock is held now
    ffa_sleep_ms(100);
    ffa_mutex_unlock(sh->m);
    return 0;
}

static void test_trylock_held(void) {
    Shared sh = { ffa_mutex_create(), NULL, ffa_sem_create(0), 0, {0} };
    FfThread *t = ffa_thread_create(hold_briefly, "holder", &sh);
    ffa_sem_wait(sh.s);
    CHECK(!ffa_mutex_trylock(sh.m));   // another thread holds it
    ffa_thread_join(t);
    CHECK(ffa_mutex_trylock(sh.m));
    ffa_mutex_unlock(sh.m);
    ffa_sem_destroy(sh.s);
    ffa_mutex_destroy(sh.m);
}

static int signal_later(void *arg) {
    Shared *sh = arg;
    ffa_sleep_ms(50);
    ffa_mutex_lock(sh->m);
    sh->value = 1;
    ffa_cond_broadcast(sh->c);
    ffa_mutex_unlock(sh->m);
    return 0;
}

static void test_cond_waits(void) {
    Shared sh = { ffa_mutex_create(), ffa_cond_create(), NULL, 0, {0} };
    // Nobody signals: false after the time asked for
    ffa_mutex_lock(sh.m);
    const double t0 = ffa_now_seconds();
    const bool signalled = ffa_cond_wait_ms(sh.c, sh.m, 60);
    const double waited = ffa_now_seconds() - t0;
    ffa_mutex_unlock(sh.m);
    CHECK(!signalled);
    CHECK(waited >= 0.055);
    // Signalled: wakes long before the timeout
    FfThread *t = ffa_thread_create(signal_later, "signal", &sh);
    ffa_mutex_lock(sh.m);
    const double t1 = ffa_now_seconds();
    while (!sh.value) ffa_cond_wait_ms(sh.c, sh.m, 5000);
    const double took = ffa_now_seconds() - t1;
    ffa_mutex_unlock(sh.m);
    ffa_thread_join(t);
    CHECK(took < 4.0);
    ffa_cond_destroy(sh.c);
    ffa_mutex_destroy(sh.m);
}

static int post_three(void *arg) {
    Shared *sh = arg;
    for (int i = 0; i < 3; i++) {
        ffa_sleep_ms(10);
        ffa_sem_post(sh->s);
    }
    return 0;
}

static void test_semaphores(void) {
    Shared sh = { NULL, NULL, ffa_sem_create(2), 0, {0} };
    CHECK(ffa_sem_wait_ms(sh.s, 0));      // the initial count
    CHECK(ffa_sem_wait_ms(sh.s, 0));
    const double t0 = ffa_now_seconds();
    CHECK(!ffa_sem_wait_ms(sh.s, 40));    // empty: times out
    CHECK(ffa_now_seconds() - t0 >= 0.035);
    FfThread *t = ffa_thread_create(post_three, "poster", &sh);
    for (int i = 0; i < 3; i++) CHECK(ffa_sem_wait_ms(sh.s, 5000));
    ffa_thread_join(t);
    ffa_sem_destroy(sh.s);
}

static int count_and_end(void *arg) {
    Shared *sh = arg;
    ffa_fetch_add(&sh->count, 1);
    return 0;
}

static void test_detach(void) {
    static Shared sh;
    // Some end before they are detached, some after: either way each frees itself (ASan checks)
    for (int i = 0; i < 50; i++) {
        FfThread *t = ffa_thread_create(count_and_end, "detached", &sh);
        CHECK(t != NULL);
        if (i % 2) ffa_sleep_ms(1);
        ffa_thread_detach(t);
    }
    const uint64_t deadline = ffa_ticks_ms() + 5000;
    while (ffa_load(&sh.count) < 50 && ffa_ticks_ms() < deadline) ffa_sleep_ms(5);
    CHECK(ffa_load(&sh.count) == 50);
    ffa_sleep_ms(50);   // the last ones finish freeing themselves before the process ends
}

static int report_self(void *arg) {
    *(FfThreadId *)arg = ffa_thread_self();
    return 0;
}

static void test_ids_and_clocks(void) {
    FfThreadId other = 0;
    ffa_thread_join(ffa_thread_create(report_self, "id", &other));
    CHECK(ffa_thread_self() != 0 && other != 0 && other != ffa_thread_self());

    const uint64_t a = ffa_ticks_ms();
    const double s0 = ffa_now_seconds();
    ffa_sleep_ms(30);
    const uint64_t b = ffa_ticks_ms();
    const double s1 = ffa_now_seconds();
    CHECK(b >= a + 25);
    CHECK(s1 - s0 >= 0.025 && s1 - s0 < 5.0);
}

int main(void) {
    printf("-- test_mutex_and_threads\n");
    test_mutex_and_threads();
    printf("-- test_trylock_held\n");
    test_trylock_held();
    printf("-- test_cond_waits\n");
    test_cond_waits();
    printf("-- test_semaphores\n");
    test_semaphores();
    printf("-- test_detach\n");
    test_detach();
    printf("-- test_ids_and_clocks\n");
    test_ids_and_clocks();
    if (failures) {
        fprintf(stderr, "test_threads: %d check(s) failed\n", failures);
        return 1;
    }
    printf("test_threads: all passed\n");
    return 0;
}
