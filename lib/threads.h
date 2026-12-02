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

/*
 * ffaudio's threads, locks and clocks (since 4.3; SDL's before): pthreads on Linux, macOS and other POSIX systems
 * (threads_posix.c), Win32's own primitives on Windows (threads_win32.c). SDL is only an audio output now, so a build
 * without SDL works (the application output, au_render()).
 *
 * Differences from SDL's that matter to the callers (docs/threading.md, "Primitives"):
 * - Mutexes are not recursive. Debug, sanitizer and chaos builds (FFAUDIO_CHECKED_LOCKS) abort on a relock and on an
 *   unlock by a thread that does not hold the lock.
 * - ffa_mutex_trylock() returns true when it took the lock; the _wait_ms() functions return true when signalled
 *   (SDL returned 0 for both).
 * - The clocks are 64 bits and monotonic: no wrap arithmetic.
 * - ffa_sem_post() never blocks or takes a lock, so the audio callback may call it (macOS uses dispatch semaphores;
 *   SDL2 built its semaphores there from a mutex and a condition).
 * - Threads start with the asynchronous signals blocked that SDL2 blocked (HUP, INT, QUIT, PIPE, ALRM, TERM, CHLD,
 *   WINCH, VTALRM, PROF), so the application's threads keep receiving them.
 *
 * Every function that creates something returns NULL when it can not (no memory, no thread left).
 */
#ifndef FFAUDIO_THREADS_H
#define FFAUDIO_THREADS_H

#include <stdbool.h>
#include <stdint.h>

typedef struct FfMutex FfMutex;
typedef struct FfCond FfCond;
typedef struct FfSem FfSem;
typedef struct FfThread FfThread;
typedef uintptr_t FfThreadId;       // never 0 for a running thread
typedef int (*FfThreadFn)(void *arg);

FfMutex *ffa_mutex_create(void);
// A mutex that lends its priority to a holder that runs at a lower one (POSIX priority inheritance; a plain mutex
// elsewhere). For locks a real-time thread takes, like the application output's mixer lock.
FfMutex *ffa_mutex_create_pi(void);
void ffa_mutex_destroy(FfMutex *m);
void ffa_mutex_lock(FfMutex *m);
bool ffa_mutex_trylock(FfMutex *m);       // true: taken
void ffa_mutex_unlock(FfMutex *m);

FfCond *ffa_cond_create(void);
void ffa_cond_destroy(FfCond *c);
void ffa_cond_wait(FfCond *c, FfMutex *m);
bool ffa_cond_wait_ms(FfCond *c, FfMutex *m, int ms);   // false: timed out (spurious wake-ups return true)
void ffa_cond_signal(FfCond *c);
void ffa_cond_broadcast(FfCond *c);

FfSem *ffa_sem_create(unsigned initial);
void ffa_sem_destroy(FfSem *s);
void ffa_sem_post(FfSem *s);              // never blocks: allowed on the audio callback
void ffa_sem_wait(FfSem *s);
bool ffa_sem_wait_ms(FfSem *s, int ms);   // false: timed out

// name: shown by debuggers and in crash reports (Linux keeps the first 15 bytes)
FfThread *ffa_thread_create(FfThreadFn fn, const char *name, void *arg);
int ffa_thread_join(FfThread *t);         // waits for the thread, frees it; the function's return value
void ffa_thread_detach(FfThread *t);      // instead of joining: the thread frees itself when it ends
FfThreadId ffa_thread_self(void);
void ffa_thread_set_low_priority(void);   // the calling thread: background work (the loudness scan)

uint64_t ffa_ticks_ms(void);              // monotonic milliseconds
double ffa_now_seconds(void);             // monotonic seconds, high resolution
void ffa_sleep_ms(int ms);

#endif //FFAUDIO_THREADS_H
