/*
 * What the tests and tools need from the platform: ffaudio's own threads, locks, clocks and atomics (lib/threads.h,
 * lib/atomics.h; built into each test, as the library does not export them), plus a few portable helpers. Tests do
 * not use SDL: it is only one of ffaudio's audio outputs.
 */
#ifndef FFAUDIO_TC_PLATFORM_H
#define FFAUDIO_TC_PLATFORM_H

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "../lib/threads.h"
#include "../lib/atomics.h"

// Milliseconds as 32 bits: differences cast to int32_t stay right across the wrap
static inline uint32_t tc_ticks(void) { return (uint32_t)ffa_ticks_ms(); }

static inline int tc_strncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        const int ca = tolower((unsigned char)a[i]), cb = tolower((unsigned char)b[i]);
        if (ca != cb) return ca - cb;
        if (!ca) return 0;
    }
    return 0;
}

// Set (overwrite) or, with value NULL, remove an environment variable
static inline void tc_setenv(const char *name, const char *value) {
#ifdef _WIN32
    char buf[1200];
    snprintf(buf, sizeof(buf), "%s=%s", name, value ? value : "");
    _putenv(buf);
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

#endif //FFAUDIO_TC_PLATFORM_H
