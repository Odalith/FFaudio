// Includes every public header and calls a function of each, without a player: the installed package is usable
#include <ffaudio.h>
#include <ffaudio_filters.h>
#include <ffaudio_loudness.h>
#include <ffaudio_meters.h>
#include <ffaudio_playlist.h>
#include <ffaudio_decoder.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    printf("ffaudio %s\n", au_get_version());
    AuFilterBuilder *fb = au_fb_create();
    if (!fb || au_fb_add_volume_db(fb, NULL, -3.0) != AU_OK) return 1;
    const int filters_ok = strlen(au_fb_peek(fb)) > 0;
    au_fb_free(fb);
    const char *text = "#EXTM3U\n/music/a.flac\n";
    const AuPlaylistFile *pl = au_playlist_parse(text, strlen(text), NULL, NULL);
    const int playlist_ok = pl && pl->count == 1;
    au_playlist_file_release(pl);
    AuSpectrum *sp = au_spectrum_create(1024);
    au_spectrum_free(sp);
    AuLevels lv;
    const int levels = au_get_levels(0.05, &lv); // no player: AU_ERR_NOT_INITIALIZED
    AuLoudness l;
    const int loudness = au_loudness_result(NULL, &l); // no meter: AU_ERR_INVALID_ARGUMENT
    AuPlayOptions *o = au_play_options_create();
    const int options_ok = o && au_play_options_set_range(o, 1, 2) == AU_OK;
    au_play_options_free(o);
    AuPlaylist *list = au_playlist_create();
    AuPlayQueue *q = au_play_queue_create();
    const int queue_ok = list && q && au_playlist_add(list, -1, "/music/a.flac") > 0 &&
                         au_play_queue_set_playlist(q, list, 0) == AU_OK && au_play_queue_peek_next(q) != NULL;
    au_play_queue_free(q);
    au_playlist_free(list);
    AuDecodeOptions *d = au_decode_options_create();
    const int decode_ok = d && au_decode_options_set_format(d, 2, 48000) == AU_OK;
    au_decode_options_free(d);
    const AuLyrics *ly = au_lyrics_parse("[00:01.00]la", 12, NULL);
    const int lyrics_ok = ly && ly->synced && ly->count == 1;
    au_lyrics_release(ly);
    printf("%s\n", au_result_string(AU_ERR_INVALID_ARGUMENT));
    return filters_ok && playlist_ok && sp && options_ok && levels == AU_ERR_NOT_INITIALIZED &&
           loudness == AU_ERR_INVALID_ARGUMENT && queue_ok && decode_ok && lyrics_ok ? 0 : 1;
}
