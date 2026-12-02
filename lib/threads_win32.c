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

// threads.h on Win32's own primitives (not winpthreads: its static initialisers failed under concurrent first use in
// soxr's check, scripts/soxr/ccrw2.h). SRW locks and condition variables take relative timeouts: no clock to choose.
#include "threads.h"

#include <windows.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

struct FfMutex {
    SRWLOCK lock;
#ifdef FFAUDIO_CHECKED_LOCKS
    volatile DWORD owner;   // the holder's thread id: SRW locks are not recursive and do not check
#endif
};
struct FfCond { CONDITION_VARIABLE cond; };
struct FfSem { HANDLE handle; };
struct FfThread {
    HANDLE handle;
    FfThreadFn fn;
    void *arg;
    int result;
    volatile LONG state;    // THREAD_RUNNING, THREAD_DONE or THREAD_DETACHED (whoever comes second frees the thread)
    char name[64];
};

enum { THREAD_RUNNING, THREAD_DONE, THREAD_DETACHED };

static void fail(const char *what) {
    fprintf(stderr, "ffaudio: %s\n", what);
    abort();
}

//+-----------------------------------------------------+
//| Mutexes                                             |
//+-----------------------------------------------------+

FfMutex *ffa_mutex_create(void) {
    FfMutex *m = calloc(1, sizeof(*m));
    if (m) InitializeSRWLock(&m->lock);
    return m;
}

FfMutex *ffa_mutex_create_pi(void) { return ffa_mutex_create(); }   // Windows boosts lock holders by itself

void ffa_mutex_destroy(FfMutex *m) {
    free(m);
}

static void took(FfMutex *m) {
#ifdef FFAUDIO_CHECKED_LOCKS
    m->owner = GetCurrentThreadId();
#else
    (void)m;
#endif
}

static void releasing(FfMutex *m) {
#ifdef FFAUDIO_CHECKED_LOCKS
    if (m->owner != GetCurrentThreadId()) fail("a mutex was unlocked by a thread that does not hold it");
    m->owner = 0;
#else
    (void)m;
#endif
}

void ffa_mutex_lock(FfMutex *m) {
#ifdef FFAUDIO_CHECKED_LOCKS
    if (m->owner == GetCurrentThreadId()) fail("a mutex was locked again by the thread that holds it");
#endif
    AcquireSRWLockExclusive(&m->lock);
    took(m);
}

bool ffa_mutex_trylock(FfMutex *m) {
    if (!TryAcquireSRWLockExclusive(&m->lock)) return false;
    took(m);
    return true;
}

void ffa_mutex_unlock(FfMutex *m) {
    releasing(m);
    ReleaseSRWLockExclusive(&m->lock);
}

//+-----------------------------------------------------+
//| Conditions                                          |
//+-----------------------------------------------------+

FfCond *ffa_cond_create(void) {
    FfCond *c = calloc(1, sizeof(*c));
    if (c) InitializeConditionVariable(&c->cond);
    return c;
}

void ffa_cond_destroy(FfCond *c) {
    free(c);
}

static bool cond_wait(FfCond *c, FfMutex *m, const DWORD ms) {
    releasing(m);
    const BOOL ok = SleepConditionVariableSRW(&c->cond, &m->lock, ms, 0);
    took(m);
    if (!ok && GetLastError() != ERROR_TIMEOUT) fail("SleepConditionVariableSRW failed");
    return ok != 0;
}

void ffa_cond_wait(FfCond *c, FfMutex *m) {
    cond_wait(c, m, INFINITE);
}

bool ffa_cond_wait_ms(FfCond *c, FfMutex *m, const int ms) {
    return cond_wait(c, m, ms > 0 ? (DWORD)ms : 0);
}

void ffa_cond_signal(FfCond *c) { WakeConditionVariable(&c->cond); }
void ffa_cond_broadcast(FfCond *c) { WakeAllConditionVariable(&c->cond); }

//+-----------------------------------------------------+
//| Semaphores                                          |
//+-----------------------------------------------------+

FfSem *ffa_sem_create(const unsigned initial) {
    FfSem *s = malloc(sizeof(*s));
    if (!s) return NULL;
    s->handle = CreateSemaphoreW(NULL, (LONG)initial, 0x7fffffff, NULL);
    if (!s->handle) {
        free(s);
        return NULL;
    }
    return s;
}

void ffa_sem_destroy(FfSem *s) {
    if (!s) return;
    CloseHandle(s->handle);
    free(s);
}

void ffa_sem_post(FfSem *s) {
    ReleaseSemaphore(s->handle, 1, NULL);
}

void ffa_sem_wait(FfSem *s) {
    WaitForSingleObject(s->handle, INFINITE);
}

bool ffa_sem_wait_ms(FfSem *s, const int ms) {
    return WaitForSingleObject(s->handle, ms > 0 ? (DWORD)ms : 0) == WAIT_OBJECT_0;
}

//+-----------------------------------------------------+
//| Threads                                             |
//+-----------------------------------------------------+

typedef HRESULT (WINAPI *SetThreadDescriptionFn)(HANDLE, PCWSTR);

static void set_thread_name(const char *name) {
    // Windows 10 1607 and newer; looked up so older systems still run
    static SetThreadDescriptionFn set_description;
    static volatile LONG looked_up;
    if (!InterlockedCompareExchange(&looked_up, 1, 0)) {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (k32) set_description = (SetThreadDescriptionFn)(void (*)(void))GetProcAddress(k32, "SetThreadDescription");
        MemoryBarrier();
        InterlockedExchange(&looked_up, 2);
    }
    else {
        while (looked_up != 2) SwitchToThread();
    }
    if (!set_description) return;
    wchar_t wide[64];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 64) > 0) set_description(GetCurrentThread(), wide);
}

static unsigned __stdcall thread_start(void *opaque) {
    FfThread *t = opaque;
    set_thread_name(t->name);
    t->result = t->fn(t->arg);
    if (InterlockedExchange(&t->state, THREAD_DONE) == THREAD_DETACHED) free(t);
    return 0;
}

FfThread *ffa_thread_create(const FfThreadFn fn, const char *name, void *arg) {
    FfThread *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    snprintf(t->name, sizeof(t->name), "%s", name ? name : "ffaudio");
    t->handle = (HANDLE)_beginthreadex(NULL, 0, thread_start, t, 0, NULL);
    if (!t->handle) {
        free(t);
        return NULL;
    }
    return t;
}

int ffa_thread_join(FfThread *t) {
    if (!t) return 0;
    WaitForSingleObject(t->handle, INFINITE);
    CloseHandle(t->handle);
    const int r = t->result;
    free(t);
    return r;
}

void ffa_thread_detach(FfThread *t) {
    if (!t) return;
    CloseHandle(t->handle);
    if (InterlockedExchange(&t->state, THREAD_DETACHED) == THREAD_DONE) free(t);
}

FfThreadId ffa_thread_self(void) {
    return (FfThreadId)GetCurrentThreadId();
}

void ffa_thread_set_low_priority(void) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
}

//+-----------------------------------------------------+
//| Clocks                                              |
//+-----------------------------------------------------+

static uint64_t qpc_frequency(void) {
    static LARGE_INTEGER freq;   // the same on every core, fixed at boot (racing first calls store the same value)
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    return (uint64_t)freq.QuadPart;
}

// The performance counter, as SDL_GetTicks: GetTickCount64() only moves every ~15.6 ms
uint64_t ffa_ticks_ms(void) {
    const uint64_t f = qpc_frequency();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const uint64_t c = (uint64_t)now.QuadPart;
    return c / f * 1000 + c % f * 1000 / f;   // no overflow of c * 1000
}

double ffa_now_seconds(void) {
    const uint64_t f = qpc_frequency();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)f;
}

void ffa_sleep_ms(const int ms) {
    if (ms <= 0) return;
    // A high-resolution waitable timer (Windows 10 1803 and newer), as SDL's delays use: Sleep() rounds up to the
    // system timer tick (15.6 ms) unless something raised the resolution
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)ms * 10000;   // relative, 100 ns units
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
            CloseHandle(timer);
            return;
        }
        CloseHandle(timer);
    }
    Sleep((DWORD)ms);
}
