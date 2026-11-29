/*
* Copyright (c) 2025 Odalith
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
 * How late a sleeping thread wakes up on this machine: informational, to compare CI machines (GitHub's macOS VMs
 * fail timing-sensitive tests that Linux, Windows and a real Mac pass). Not a CTest; CI prints it.
 *
 *   timer_jitter [iterations]      (default 400 per measurement)
 *
 * Three ways ffaudio's threads wait, each measured idle and with every CPU kept busy:
 *   delay      SDL_Delay(5 ms), as SDL's dummy and disk audio drivers pace their callback
 *   timeout    SDL_SemWaitTimeout(5 ms) that nobody posts, as the control thread's idle wake
 *   wake       the time from SDL_SemPost() in one thread to the waiting thread running, as the audio callback
 *              waking the control thread
 * Prints the lateness (beyond the 5 ms asked for; for wake, the whole latency) as percentiles in microseconds, and
 * how many were later than 5 ms and 20 ms (a 2048-frame audio buffer at 48 kHz lasts 43 ms).
 */

#include <stdio.h>
#include <stdlib.h>
#include <SDL2/SDL.h>

static int n_iter = 400;
static double ticks_per_us;
static SDL_atomic_t busy_stop;

static double now_us(void) { return (double)SDL_GetPerformanceCounter() / ticks_per_us; }

static int cmp_double(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void report(const char *what, double *v, const int n) {
    qsort(v, (size_t)n, sizeof(double), cmp_double);
    int over5 = 0, over20 = 0;
    for (int i = 0; i < n; i++) {
        over5 += v[i] > 5000;
        over20 += v[i] > 20000;
    }
    printf("  %-28s p50 %7.0f  p90 %7.0f  p99 %7.0f  max %7.0f us   >5 ms %3d  >20 ms %3d  (of %d)\n", what,
           v[n / 2], v[n * 9 / 10], v[n * 99 / 100], v[n - 1], over5, over20, n);
}

static void measure_delay(const char *phase) {
    double *v = malloc(sizeof(double) * (size_t)n_iter);
    for (int i = 0; i < n_iter; i++) {
        const double t0 = now_us();
        SDL_Delay(5);
        v[i] = now_us() - t0 - 5000;
    }
    char name[64];
    snprintf(name, sizeof(name), "delay 5 ms, %s", phase);
    report(name, v, n_iter);
    free(v);
}

static void measure_timeout(const char *phase) {
    SDL_sem *sem = SDL_CreateSemaphore(0);
    double *v = malloc(sizeof(double) * (size_t)n_iter);
    for (int i = 0; i < n_iter; i++) {
        const double t0 = now_us();
        SDL_SemWaitTimeout(sem, 5);
        v[i] = now_us() - t0 - 5000;
    }
    char name[64];
    snprintf(name, sizeof(name), "timeout 5 ms, %s", phase);
    report(name, v, n_iter);
    free(v);
    SDL_DestroySemaphore(sem);
}

typedef struct Wake {
    SDL_sem *go, *done;
    double posted_at;   // written before the post, read after the wait (the semaphore orders them)
    double *v;
} Wake;

static int waiter(void *arg) {
    Wake *w = arg;
    for (int i = 0; i < n_iter; i++) {
        SDL_SemWait(w->go);
        w->v[i] = now_us() - w->posted_at;
        SDL_SemPost(w->done);
    }
    return 0;
}

static void measure_wake(const char *phase) {
    Wake w = { SDL_CreateSemaphore(0), SDL_CreateSemaphore(0), 0, malloc(sizeof(double) * (size_t)n_iter) };
    SDL_Thread *t = SDL_CreateThread(waiter, "waiter", &w);
    for (int i = 0; i < n_iter; i++) {
        SDL_Delay(2);   // let the waiter go to sleep
        w.posted_at = now_us();
        SDL_SemPost(w.go);
        SDL_SemWait(w.done);
    }
    SDL_WaitThread(t, NULL);
    char name[64];
    snprintf(name, sizeof(name), "wake after post, %s", phase);
    report(name, w.v, n_iter);
    free(w.v);
    SDL_DestroySemaphore(w.go);
    SDL_DestroySemaphore(w.done);
}

static int burn(void *arg) {
    (void)arg;
    volatile unsigned x = 1;
    while (!SDL_AtomicGet(&busy_stop)) x = x * 1664525u + 1013904223u;
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1) n_iter = atoi(argv[1]) > 10 ? atoi(argv[1]) : 10;
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    ticks_per_us = (double)SDL_GetPerformanceFrequency() / 1e6;
    const int cpus = SDL_GetCPUCount();
    SDL_version v;
    SDL_GetVersion(&v);   // the library loaded, not the headers built against
    printf("timer jitter: %s, %d CPUs, SDL %d.%d.%d, %d iterations each\n", SDL_GetPlatform(), cpus, v.major, v.minor,
           v.patch, n_iter);

    measure_delay("idle");
    measure_timeout("idle");
    measure_wake("idle");

    // Every CPU busy, as when the tests decode, resample and mix at once
    SDL_Thread *burners[64];
    const int n_burn = cpus < 64 ? cpus : 64;
    SDL_AtomicSet(&busy_stop, 0);
    for (int i = 0; i < n_burn; i++) burners[i] = SDL_CreateThread(burn, "burn", NULL);
    char phase[32];
    snprintf(phase, sizeof(phase), "%d busy", n_burn);
    measure_delay(phase);
    measure_timeout(phase);
    measure_wake(phase);
    SDL_AtomicSet(&busy_stop, 1);
    for (int i = 0; i < n_burn; i++) SDL_WaitThread(burners[i], NULL);

    SDL_Quit();
    return 0;
}
