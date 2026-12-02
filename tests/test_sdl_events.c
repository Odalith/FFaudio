/*
 * ffaudio watches SDL's event queue for device changes but takes nothing from it: an application that uses SDL too
 * (and shares ffaudio's SDL, a build against a shared SDL2) keeps its events. Only built for such builds.
 */
#include "test_common.h"
#include <string.h>
#include <SDL2/SDL.h>

static void test_sdl_events_left_alone(void) {
    REQUIRE(tc_init_player(0) == 0);
    const Uint32 type = SDL_RegisterEvents(1);
    REQUIRE(type != (Uint32)-1);
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    REQUIRE(SDL_PushEvent(&ev) == 1);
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
