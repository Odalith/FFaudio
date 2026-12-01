/* SoX Resampler Library      Copyright (c) 2007-13 robs@users.sourceforge.net
 * Licence for this file: LGPL v2.1                  See LICENCE for details. */

/* Concurrent Control with "Readers" and "Writers", P.J. Courtois et al, 1971 */

/* Changed for ffaudio (scripts/build-deps.sh copies this over soxr 0.1.3's src/ccrw2.h): without OpenMP the
 * original makes every lock a no-op, so soxr's shared FFT table cache (fft4g_cache.h) is grown by one thread while
 * others read it. Its plain-C engines use that cache: the 64-bit one (precision > 20) on every CPU without AVX and
 * on all ARM, the 32-bit one on Linux arm64 too. Two resamplers starting at once then crash or give wrong output.
 * Here the locks are a reader/writer lock (pthreads; Windows' SRWLOCK on Windows), initialised statically
 * (CCRW2_INIT; fft4g_cache.h is changed to use it, and to start with an empty cache instead of initialising one at
 * first use). For builds without OpenMP only, as build-deps.sh makes them. */

#if !defined soxr_ccrw2_included
#define soxr_ccrw2_included

#if defined SOXR_LIB
#include "internal.h"
#endif

#if defined _OPENMP
#error "ffaudio's ccrw2.h is for soxr built without OpenMP (WITH_OPENMP=OFF)"
#endif

#if defined _WIN32

/* Windows' own slim reader/writer lock: initialised statically with zeros (winpthreads' static rwlock initialiser
 * still let concurrent first use go wrong in a few runs of check_soxr) */
#include <windows.h>

typedef SRWLOCK ccrw2_t;
#define CCRW2_INIT SRWLOCK_INIT
#define ccrw2_become_reader(p) AcquireSRWLockShared(&(p))
#define ccrw2_cease_reading(p) ReleaseSRWLockShared(&(p))
#define ccrw2_become_writer(p) AcquireSRWLockExclusive(&(p))
#define ccrw2_cease_writing(p) ReleaseSRWLockExclusive(&(p))

#else

#include <pthread.h>

typedef pthread_rwlock_t ccrw2_t;
#define CCRW2_INIT PTHREAD_RWLOCK_INITIALIZER
#define ccrw2_become_reader(p) pthread_rwlock_rdlock(&(p))
#define ccrw2_cease_reading(p) pthread_rwlock_unlock(&(p))
#define ccrw2_become_writer(p) pthread_rwlock_wrlock(&(p))
#define ccrw2_cease_writing(p) pthread_rwlock_unlock(&(p))

#endif

#define ccrw2_init(p) (void)(p)    /* initialised statically: two first users at once must not both initialise it */
#define ccrw2_clear(p) (void)(p)   /* only at exit */

#endif
