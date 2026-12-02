/*
 * Copyright (c) 2026 Odalith
 *
 * ffaudio is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * ffaudio is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFaudio; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

// threads.h on pthreads: Linux, macOS and other POSIX systems
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // pthread_setname_np(), sem_clockwait(), gettid
#endif

#include "threads.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#else
#include <semaphore.h>
#endif
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

struct FfMutex { pthread_mutex_t m; };
struct FfCond { pthread_cond_t c; };
#ifdef __APPLE__
struct FfSem { dispatch_semaphore_t s; };
#else
struct FfSem { sem_t s; };
#endif
struct FfThread {
    pthread_t thread;
    FfThreadFn fn;
    void *arg;
    int result;
    int state;          // THREAD_RUNNING, THREAD_DONE or THREAD_DETACHED (whoever comes second frees the thread)
    char name[16];
};

enum { THREAD_RUNNING, THREAD_DONE, THREAD_DETACHED };

static void fail(const char *what, const int err) {
    fprintf(stderr, "ffaudio: %s failed: %s\n", what, strerror(err));
    abort();
}

//+-----------------------------------------------------+
//| Mutexes                                             |
//+-----------------------------------------------------+

static FfMutex *mutex_create(const bool inherit) {
    FfMutex *m = malloc(sizeof(*m));
    if (!m) return NULL;
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
#ifdef FFAUDIO_CHECKED_LOCKS
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
#endif
#if defined(_POSIX_THREAD_PRIO_INHERIT) && _POSIX_THREAD_PRIO_INHERIT > 0
    if (inherit) pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
#else
    (void)inherit;
#endif
    const int err = pthread_mutex_init(&m->m, &attr);
    pthread_mutexattr_destroy(&attr);
    if (err) {
        free(m);
        return NULL;
    }
    return m;
}

FfMutex *ffa_mutex_create(void) { return mutex_create(false); }
FfMutex *ffa_mutex_create_pi(void) { return mutex_create(true); }

void ffa_mutex_destroy(FfMutex *m) {
    if (!m) return;
    pthread_mutex_destroy(&m->m);
    free(m);
}

void ffa_mutex_lock(FfMutex *m) {
    const int err = pthread_mutex_lock(&m->m);
    if (err) fail("pthread_mutex_lock (a relock?)", err);
}

bool ffa_mutex_trylock(FfMutex *m) {
    const int err = pthread_mutex_trylock(&m->m);
    if (err && err != EBUSY) fail("pthread_mutex_trylock", err);
    return err == 0;
}

void ffa_mutex_unlock(FfMutex *m) {
    const int err = pthread_mutex_unlock(&m->m);
    if (err) fail("pthread_mutex_unlock (not the holder?)", err);
}

//+-----------------------------------------------------+
//| Conditions                                          |
//+-----------------------------------------------------+

FfCond *ffa_cond_create(void) {
    FfCond *c = malloc(sizeof(*c));
    if (!c) return NULL;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
#ifndef __APPLE__
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);   // timeouts do not move with the wall clock
#endif
    const int err = pthread_cond_init(&c->c, &attr);
    pthread_condattr_destroy(&attr);
    if (err) {
        free(c);
        return NULL;
    }
    return c;
}

void ffa_cond_destroy(FfCond *c) {
    if (!c) return;
    pthread_cond_destroy(&c->c);
    free(c);
}

void ffa_cond_wait(FfCond *c, FfMutex *m) {
    const int err = pthread_cond_wait(&c->c, &m->m);
    if (err) fail("pthread_cond_wait", err);
}

#ifndef __APPLE__
static struct timespec deadline_after(const clockid_t clock, const int ms) {
    struct timespec ts;
    clock_gettime(clock, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}
#endif

bool ffa_cond_wait_ms(FfCond *c, FfMutex *m, int ms) {
    if (ms < 0) ms = 0;
#ifdef __APPLE__
    const struct timespec rel = { ms / 1000, (long)(ms % 1000) * 1000000L };
    const int err = pthread_cond_timedwait_relative_np(&c->c, &m->m, &rel);
#else
    const struct timespec ts = deadline_after(CLOCK_MONOTONIC, ms);
    const int err = pthread_cond_timedwait(&c->c, &m->m, &ts);
#endif
    if (err && err != ETIMEDOUT) fail("pthread_cond_timedwait", err);
    return err == 0;
}

void ffa_cond_signal(FfCond *c) { pthread_cond_signal(&c->c); }
void ffa_cond_broadcast(FfCond *c) { pthread_cond_broadcast(&c->c); }

//+-----------------------------------------------------+
//| Semaphores                                          |
//+-----------------------------------------------------+

FfSem *ffa_sem_create(const unsigned initial) {
    FfSem *s = malloc(sizeof(*s));
    if (!s) return NULL;
#ifdef __APPLE__
    // Created at 0 and signalled up: libdispatch traps when a semaphore is released below the count it was made with
    s->s = dispatch_semaphore_create(0);
    if (!s->s) {
        free(s);
        return NULL;
    }
    for (unsigned i = 0; i < initial; i++) dispatch_semaphore_signal(s->s);
#else
    if (sem_init(&s->s, 0, initial) != 0) {
        free(s);
        return NULL;
    }
#endif
    return s;
}

void ffa_sem_destroy(FfSem *s) {
    if (!s) return;
#ifdef __APPLE__
    dispatch_release(s->s);
#else
    sem_destroy(&s->s);
#endif
    free(s);
}

void ffa_sem_post(FfSem *s) {
#ifdef __APPLE__
    dispatch_semaphore_signal(s->s);
#else
    sem_post(&s->s);
#endif
}

void ffa_sem_wait(FfSem *s) {
#ifdef __APPLE__
    dispatch_semaphore_wait(s->s, DISPATCH_TIME_FOREVER);
#else
    while (sem_wait(&s->s) != 0 && errno == EINTR) {}
#endif
}

bool ffa_sem_wait_ms(FfSem *s, int ms) {
    if (ms < 0) ms = 0;
#ifdef __APPLE__
    return dispatch_semaphore_wait(s->s, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * 1000000)) == 0;
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 30))
    const struct timespec ts = deadline_after(CLOCK_MONOTONIC, ms);
    int r;
    while ((r = sem_clockwait(&s->s, CLOCK_MONOTONIC, &ts)) != 0 && errno == EINTR) {}
    return r == 0;
#else
    const struct timespec ts = deadline_after(CLOCK_REALTIME, ms);
    int r;
    while ((r = sem_timedwait(&s->s, &ts)) != 0 && errno == EINTR) {}
    return r == 0;
#endif
}

//+-----------------------------------------------------+
//| Threads                                             |
//+-----------------------------------------------------+

static void *thread_start(void *opaque) {
    FfThread *t = opaque;
#if defined(__linux__)
    pthread_setname_np(pthread_self(), t->name);
#elif defined(__APPLE__)
    pthread_setname_np(t->name);
#endif
    t->result = t->fn(t->arg);
    if (__atomic_exchange_n(&t->state, THREAD_DONE, __ATOMIC_ACQ_REL) == THREAD_DETACHED) free(t);
    return NULL;
}

FfThread *ffa_thread_create(const FfThreadFn fn, const char *name, void *arg) {
    FfThread *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "ffaudio");

    // Signals for the process go to the application's threads, as with SDL2's threads: the new thread inherits this
    // mask from its first instruction on
    sigset_t block, old;
    sigemptyset(&block);
    static const int sigs[] = { SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGALRM, SIGTERM, SIGCHLD, SIGWINCH, SIGVTALRM,
                                SIGPROF };
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) sigaddset(&block, sigs[i]);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    const int err = pthread_create(&t->thread, NULL, thread_start, t);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (err) {
        errno = err;
        free(t);
        return NULL;
    }
    return t;
}

int ffa_thread_join(FfThread *t) {
    if (!t) return 0;
    pthread_join(t->thread, NULL);
    const int r = t->result;
    free(t);
    return r;
}

void ffa_thread_detach(FfThread *t) {
    if (!t) return;
    pthread_detach(t->thread);
    if (__atomic_exchange_n(&t->state, THREAD_DETACHED, __ATOMIC_ACQ_REL) == THREAD_DONE) free(t);
}

FfThreadId ffa_thread_self(void) {
    return (FfThreadId)pthread_self();
}

void ffa_thread_set_low_priority(void) {
#if defined(__linux__)
    // Linux threads have their own nice value (what SDL2 set for SDL_THREAD_PRIORITY_LOW)
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
#else
    struct sched_param param;
    int policy;
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
        param.sched_priority = sched_get_priority_min(policy);
        pthread_setschedparam(pthread_self(), policy, &param);
    }
#endif
}

//+-----------------------------------------------------+
//| Clocks                                              |
//+-----------------------------------------------------+

uint64_t ffa_ticks_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

double ffa_now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void ffa_sleep_ms(const int ms) {
    if (ms <= 0) return;
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L }, left;
    while (nanosleep(&ts, &left) != 0 && errno == EINTR) ts = left;
}
