/*
 * ffaudio watches SDL's event queue for device changes but takes nothing from it: an application that uses SDL too
 * (and shares ffaudio's SDL, a build against a shared SDL2) keeps its events. Only built for such builds.
 */
#include "test_common.h"
#include <string.h>
#ifdef FFAUDIO_TEST_SDL3
#include <SDL3/SDL.h>
#else
#include <SDL2/SDL.h>
#endif

static void test_sdl_events_left_alone(void) {
    REQUIRE(tc_init_player(0) == 0);
    const Uint32 type = SDL_RegisterEvents(1);
#ifdef FFAUDIO_TEST_SDL3
    REQUIRE(type != 0);
#else
    REQUIRE(type != (Uint32)-1);
#endif
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
#ifdef FFAUDIO_TEST_SDL3
    REQUIRE(SDL_PushEvent(&ev));
#else
    REQUIRE(SDL_PushEvent(&ev) == 1);
#endif
    au_play(fx("s44_stereo.flac"), NULL);
    tc_sleep_ms(300);   // dozens of control thread iterations
    CHECK(SDL_PeepEvents(&ev, 1, SDL_GETEVENT, type, type) == 1);
    au_shutdown();
}

int main(int argc, char **argv) {
    tc_setup(argc, argv);
    RUN_TEST(test_sdl_events_left_alone);
    return tc_finish("test_sdl_events");
}
