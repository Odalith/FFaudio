<img width="1815" height="150" alt="banner" src="https://github.com/user-attachments/assets/46466334-645f-4585-a24c-55f315cc892c" />

⚠️ This project is in beta since 2.0.0. 4.0.0 changes the API again (`au_init()` with plain parameters, a reusable
options object per track, `int` results everywhere, fixed-size events): [docs/migrating-3-to-4.md](docs/migrating-3-to-4.md)
lists every change, [docs/migrating-2-to-3.md](docs/migrating-2-to-3.md) maps 2.x to 3.0.

### FFaudio is a music playback library for C99, built on FFmpeg, playing through SDL3 or into your own audio output.
It started as a heavily modified FFplay, so credit for the original design goes to the FFmpeg team and contributors.
The goal: a full-featured, high-quality player engine that covers ~98% of music playback needs.

## Features
- Plays basically any file with an audio stream that FFmpeg can decode
  (tested with mp3, flac, wav, aiff, m4a/aac, wma, ogg/oga and dsf)
- **Gapless playback**: queue the next track with `au_queue()`; the handover happens inside the audio
  callback on the exact sample, and resampler tails are flushed so nothing is lost at the join
- **Crossfades** with a configurable length and curve for every transition: natural track end, skip,
  play, stop and pause/resume, plus per-track overrides
- **High quality output**: everything is mixed in 32-bit float at the device's own sample rate and channel
  layout, resampled with soxr when available; integer devices get TPDF dither
- **ReplayGain / R128**: tags are applied automatically (track or album mode, preamp, fallback gain for untagged
  files, clipping prevention); R128 gain tags (the Opus standard, read from any format) are converted to the
  ReplayGain reference
- **Loudness analysis**: measure files (EBU R128 / ITU-R BS.1770-4 integrated loudness, loudness range, true
  peak) per track and per album, independent of playback, and get ReplayGain/R128 gains back. Read only:
  ffaudio never modifies your files
- **Metadata**: tags (normalized names across formats), track/disc numbers and format details, for playing
  tracks or by probing a file without playing it, and embedded cover art (FLAC, MP3, M4A, Ogg/Opus, APE)
- **Playlist files**: `.m3u`, `.m3u8` and `.pls`, local or from a URL (internet radio stations), read into a list
  of entries for the player
- **Cue sheets and chapters**: albums in one file with a `.cue` sheet (or one embedded in the file) and audiobooks
  with chapters play as separate tracks that join without a gap and without a sample lost; any range of a file plays
  like a track of its own, and seeks are exact to the sample
- **Playlists and a play queue**: lists with ids that copies keep (insert anywhere, move, sort by built-in keys or
  your own), and a queue of what plays: up next, the playlist in order or shuffled (shuffle keeps your order, and
  turning it off continues from the current track), repeat, and previous through what was heard. It only keeps the
  order; you play the entries, gaplessly, as before
- **Decoded audio and waveforms**: any file or URL as float samples in the format you ask for, without the player
  (export, transcoding, another audio engine), with exact ranges and seeks; and waveform data for seek bars
- **Your own audio output** (4.3): instead of a device, the application takes the finished mix with `au_render()`
  from its audio callback (real time, never waits) or `au_render_offline()` (as fast as decoding goes, the same
  output every run), with gapless, crossfades, ReplayGain, filters and meters: for game engines, DAW plugins, other
  audio stacks, and exports
- **Audio fingerprints** (4.3): Chromaprint fingerprints of files and streams, as AcoustID's lookup takes them (the
  same as `fpcalc`), and a local comparison that finds the same recording in two files (duplicates, other rips)
- **Lyrics**: `.lrc` files next to a track and lyrics tags, synced (LRC times) or plain
- **Level meters and spectrum**: peak and RMS per channel and an FFT spectrum of what is being heard, for VU meters
  and visualizers, read from any thread without ever holding up the audio
- **Filters**: any FFmpeg filtergraph per track and/or globally, changeable while playing, with helpers for
  graphic and parametric EQ (AutoEq / EqualizerAPO profiles), bass/treble, balance, width, mono, channel swap,
  crossfeed, bs2b, compressor and limiter, and click and clipping repair for damaged sources
- Volume up to 200 % with smooth ramps (no zipper noise), mute, pause, seek by time or percentage, looping
- Playback speed 0.25x to 4x, keeping the pitch or tape-style, changeable while playing without gaps
- Events for track open/start/end, prepare-next, restarts (seek/loop), duration, buffering, "now playing", device
  changes and logs: to a callback, or queued for polling on the application's own thread
- Follows the system default device (SDL3, or SDL2 as a build option), or uses a chosen one and falls back to the default if it disappears;
  `AU_EVENT_DEVICES_CHANGED` reports outputs that are plugged in or removed
- Surround files up to 7.1 play on multichannel outputs with SDL's speaker order, or are mixed down at full level
  (like mpv), normalized (never clips), or with your own filters (e.g. `sofalizer` for headphones); mono and stereo
  files can be spread over every speaker of a surround output
- Safe to drive from any thread, including from its own event callback: no function waits for the player's threads
  (except `au_shutdown()`, which stops them)
- Linux and Windows (MSYS2) tested; macOS tested on Intel (a real Mac) and on Apple silicon in CI only; Android and
  iOS untested
- LGPL-2.1

## Downloads
[Releases](https://github.com/Odalith/ffAudio/releases) have ready-built archives for Linux (x86_64, and arm64 since
4.2; glibc 2.39+), Windows x86_64 (MinGW/UCRT) and macOS (x86_64 for macOS 10.15+, arm64 for macOS 11+). Each contains ffaudio, an LGPL build of
FFmpeg trimmed for audio playback (every audio decoder, demuxer and audio filter, and http/https for streams; no
encoders or video), soxr, Chromaprint (from 4.3) and bs2b, with headers, pkg-config and CMake files
(`find_package(ffaudio)`). SDL 3 is linked into libffaudio (from 4.3; audio only, none of its symbols exported), so
nothing else is needed from the system, on Linux too; an application that uses SDL itself keeps its own, separate
copy. The FFmpeg, soxr, Chromaprint and SDL sources are attached to each release, and `scripts/build-deps.sh` rebuilds
them.

macOS: the arm64 archive is built and tested on GitHub's Apple silicon runners, not yet on a real Mac. The libraries
are not notarized, so after a download macOS may refuse to load them until the quarantine flag is removed:
`xattr -dr com.apple.quarantine ffaudio-<version>-macos-<arch>`.

## Building
Requires CMake ≥ 3.20, GCC or Clang (MinGW on Windows) and FFmpeg ≥ 6.0 (libavcodec, libavformat, libavfilter,
libswresample, libavutil) with pkg-config; for the device output SDL ≥ 3.2 (or SDL2 ≥ 2.24); for fingerprints
Chromaprint ≥ 1.4. ffaudio is a shared library only. Applications may use any
compiler, MSVC included: the headers are plain C, also valid C++.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure   # makes the test files first (needs the ffmpeg CLI and bash)
cmake --install build                        # installs headers, the library, ffaudio.pc and CMake targets
```

Options: `-DFFAUDIO_SANITIZER=address|thread|undefined`, `-DFFAUDIO_BUILD_TESTS=OFF`, `-DFFAUDIO_BUILD_TOOLS=OFF`
(manual player, loudness_scan, soak), `-DFFAUDIO_INSTALL=OFF`, `-DFFAUDIO_RELOCATABLE=ON` (Linux/macOS: find bundled
libraries next to libffaudio, for archives like the release ones). Tests, tools and install rules are on by default
only when ffaudio is the top-level project.

Output and optional parts:
- `-DFFAUDIO_SDL=AUTO|3|2|OFF`: the device output. AUTO takes SDL3 if found, else SDL2. OFF builds without SDL: only
  the application output (`au_render()`) then, and `au_init()` says `AU_ERR_UNSUPPORTED` unless `AU_HINT_OUTPUT` is
  "application".
- `-DFFAUDIO_SDL_STATIC=ON`: link a static SDL3 (`SDL3::SDL3-static`) into libffaudio with its symbols hidden, as the
  release builds do (`scripts/build-sdl3.sh` builds one with audio and events only). A shared SDL3 works too; on
  Linux `au_init()` then checks that SDL's functions resolve to libSDL3, as an application linking SDL2 could
  capture them.
- `-DFFAUDIO_CHROMAPRINT=AUTO|ON|OFF`: audio fingerprints (pkg-config `libchromaprint`); without it
  `au_fingerprint_analyze()` returns `AU_ERR_UNSUPPORTED`.

Consumers: `pkg-config --cflags --libs ffaudio`, or `find_package(ffaudio)` and link `ffaudio::ffaudio`; a project
that builds ffaudio with `add_subdirectory()` links the same `ffaudio::ffaudio`.

## Usage

### 1. Start the player
```c
#include <ffaudio.h>

static void on_event(const AuEvent *e, void *user) {
    switch (e->type) {
        case AU_EVENT_TRACK_ENDED:
            printf("track %d ended%s\n", e->handle,
                   e->data.ended.reason == AU_END_SKIPPED ? " (skipped)" :
                   e->data.ended.reason == AU_END_ERROR ? " (error)" : "");
            break;
        case AU_EVENT_PREPARE_NEXT:
            // The current track ends soon: queue the next one for a gapless (or crossfaded) transition
            au_queue(next_file_in_my_playlist(), NULL);
            break;
        case AU_EVENT_LOG:
            if (e->data.log.level >= AU_LOG_ERROR) fprintf(stderr, "%s\n", e->data.log.message);
            break;
        default:
            break;
    }
}

// The name the system's sound settings show; on_event (or NULL, and take events with au_poll_event() on a thread of
// your choice); user data for on_event
au_init("My Player", on_event, NULL);

// Every setting has a setter, usable any time after au_init(), also before anything plays
au_set_volume(0.8f);         // linear gain 0..2: 1 = 100 %, above that loud parts can clip
au_set_device(NULL);         // or a name from au_list_devices(); NULL = the system default, followed when it changes
au_open_device();            // optional: open it now rather than with the first track; AU_EVENT_DEVICE says how it went
```
`au_init()` takes only what is fixed for the player's lifetime. The output device opens when the first track is played
or queued, with the device and format chosen until then (or at `au_open_device()`), so choosing them never opens it
twice.
Everything the player reports is an `AuEvent`: a type, the track's handle and per-type data (`data.ended`,
`data.restarted`, `data.device`, ...). Without `on_event`, events wait in a queue for `au_poll_event()` (or
`au_wait_event()` on a thread of its own), which suits UI loops and languages that want them on their own thread.

### 2. Play
```c
int32_t handle = au_play("/music/song.flac", NULL);

AuPlayOptions *opts = au_play_options_create();   // reusable: au_play() and au_queue() copy it
au_play_options_set_range(opts, 30, 60);
au_queue("/music/next.mp3", opts);    // starts gaplessly when song.flac ends; plays 0:30 to 1:30 as a 60 s track
au_play_options_free(opts);

au_pause(true);
au_seek(90);                          // seconds; au_seek_fraction(0.5) jumps to the middle
au_skip();
au_stop();

au_set_speed(1.25, true);             // 0.25..4; true keeps the pitch, false is tape-style
au_set_volume(0.5f);

AuStatus st;
au_get_status(&st);                   // the audible track, its position and duration, the settings, the format
```
No function waits for the player: changes are queued and done in order on ffaudio's control thread, and what follows
from them comes as events (`AU_EVENT_TRACK_STARTED`, `AU_EVENT_TRACK_OPENED`, ...). `au_get_status()` is a snapshot;
the settings in it are the last ones set, also before the control thread has applied them. At other speeds,
positions and durations stay in the file's own seconds, while crossfade lengths and `prepare_next_seconds` stay in
wall clock time; a speed change is heard within about half a second and never leaves a gap.

Ranges and seeks are exact to the sample. A range plays like a track of its own (its position, duration, seeks and
events count from its start), and consecutive ranges of one file join with nothing missing or doubled, also when the
file is resampled to the device's rate. Lossy files start each range or seek a little earlier, so the decoder has
settled by the first sample that plays.

Devices: `au_list_devices()` lists the outputs (free the list with `au_free_devices()`), `au_get_device_name()` names
the one in use, `au_set_device(name)` switches (NULL = follow the system default), and `AU_EVENT_DEVICES_CHANGED`
comes when outputs are plugged in or removed. A chosen device that can not be opened or disappears falls back to the
default (`data.device.fell_back`).

### 3. Crossfades
```c
const AuCrossfade xf = {
    .on_track_end = { .seconds = 6.0, .curve = AU_FADE_EQUAL_POWER },
    .on_skip      = { .seconds = 0.8, .curve = AU_FADE_S_CURVE },
    .on_play      = { .seconds = 0.8, .curve = AU_FADE_S_CURVE },
    .on_stop      = { .seconds = 0.5, .curve = AU_FADE_LINEAR },
    .on_pause     = { .seconds = 0.2, .curve = AU_FADE_S_CURVE },
};
au_set_crossfade(&xf);   // NULL = gapless + hard cuts

// One track can ask for something else, e.g. no crossfade inside a live album:
const AuFade none = { 0 };
AuPlayOptions *gapless = au_play_options_create();
au_play_options_set_fade_in(gapless, &none);
au_queue("/music/live/track2.flac", gapless);
```
Curves: linear, equal power, s-curve, logarithmic, exponential, or your own `AuFadeCurveFn`.
Tracks shorter than `min_track_seconds` (default: twice the fade) and tracks of unknown length play gapless.
Seeks always cut.

### 4. Filters
Filters run after the input has been converted to the output format, so they always see float samples at the
device's rate and channel count (`AuStatus.sample_rate`, `.channels`). Where they sit among the other stages:
[Audio processing chain](#audio-processing-chain).

```c
#include <ffaudio_filters.h>

AuFilterBuilder *fb = au_fb_create();
AuEqualizer eq = au_equalizer_defaults();   // 31 Hz ... 16 kHz octave bands
eq.gain_db[0] = 3.0;
eq.gain_db[9] = -2.0;
eq.preamp_db = -3.0;                        // headroom for the boost
au_fb_add_equalizer(fb, "eq", &eq);         // named: each band can be changed while playing
au_fb_add_crossfeed(fb, NULL, NULL);        // no name, default settings

au_set_filters(au_fb_peek(fb));             // every track, changes apply while playing; the string is copied
au_fb_free(fb);

// Per track
AuPlayOptions *opts = au_play_options_create();
au_play_options_set_filters(opts, "atempo=1.1");   // AU_ERR_INVALID_ARGUMENT for a graph FFmpeg refuses
au_play("/music/song.flac", opts);

// Runtime parameter changes without rebuilding the graph
au_send_filter_command(0, "equalizer@eq_9", "g", "-4");   // band 9 to -4 dB
```
Any [FFmpeg filter](https://ffmpeg.org/ffmpeg-filters.html) string works; `au_validate_filters()` checks one.
Changes take effect within about half a second (the audio that is already decoded plays out first). Numbers in
filter strings are read the same whatever locale the application set.

Headphone correction, the stereo image and dynamics:
```c
AuParametricEq peq;
char err[128];
if (au_parametric_eq_parse(autoeq_text, &peq, err, sizeof(err)) == AU_OK)  // AutoEq ParametricEQ.txt
    au_fb_add_parametric_eq(fb, NULL, &peq);
au_fb_add_tone(fb, NULL, 3.0, -1.0);              // bass and treble in dB

AuStereo st = au_stereo_defaults();               // stereo outputs only
st.balance = -0.2;                                // or .width = 0 for mono, .swap = true
au_fb_add_stereo(fb, "st", &st);                  // instance name: "stereotools@st"

const AuCompressor night = au_compressor_night(); // or au_compressor_defaults() for gentle levelling
au_fb_add_compressor(fb, NULL, &night);
au_fb_add_limiter(fb, NULL, NULL);                // -1 dBFS ceiling, last in the chain

// later, instantly and without rebuilding:
au_send_filter_command(0, "stereotools@st", "balance_out", "0.3");
```
Named filters can be changed with commands; a command reaches the tracks that are playing, so also set the updated
string for tracks that start later. `au_filter_available()` tells whether this FFmpeg build has a filter (bs2b
needs libbs2b); the helpers return `AU_ERR_UNSUPPORTED` when it does not.

Repairing damaged sources (vinyl and shellac transfers, clipped masters). These need the samples as they are stored,
so they go in the source filters, which run on each track's decoded audio before the conversion to the output
format:
```c
AuFilterBuilder *repair = au_fb_create();
au_fb_add_declick(repair, NULL, NULL);            // clicks and crackle
au_fb_add_declip(repair, NULL, NULL);             // rebuilds clipped peaks
au_set_source_filters(au_fb_peek(repair));        // every track, at the file's own rate and channels
au_fb_free(repair);

AuFilterBuilder *after = au_fb_create();
au_fb_add_limiter(after, NULL, NULL);             // rebuilt peaks can go past full scale
au_set_filters(au_fb_peek(after));
au_fb_free(after);
```
Declip finds clipping by its flat tops, which resampling to the device rate smooths away; as an ordinary filter it
would repair nothing whenever the file and the device rates differ. On music each repair costs about 5 % of one
core per track.

### Network streams
URLs work wherever paths do: files on web and music servers (seekable when the server supports range requests),
Icecast/SHOUTcast internet radio and HLS (`.m3u8`).
```c
const AuNetworkSettings net = { .user_agent = "myplayer/1.0", .timeout_seconds = 15 };
au_set_network(&net);                                   // optional; also applies to au_probe() and analysis

au_play("https://radio.example.com/stream.mp3", NULL);

AuPlayOptions *server = au_play_options_create();   // keep it for every track of that server
au_play_options_set_http_headers(server, "Authorization: Bearer abc123");
au_queue("https://music.example.com/rest/stream?id=42", server);
```
Network tracks buffer before they start (`AuNetworkSettings.buffer_seconds`, default 2 s) and read ahead up to
`max_buffer_seconds` (10 s). When the network falls behind, the track waits for a full buffer again instead of
stuttering: its position holds, and it fades back in. `AU_EVENT_BUFFERING` (`data.buffering.active`,
`.buffered_seconds`) reports both, for a "buffering..." display. Live streams (internet radio, live HLS) have no
duration and ignore seeks; `AuMediaInfo.live` and `.seekable` tell them apart. `AU_EVENT_STREAM_METADATA` reports
"now playing" changes (Icecast/SHOUTcast titles, new tags inside Ogg/Opus streams) when they are heard, not when they
are read ahead; `au_track_info()` then has the same title and artist, and the station's `icy-name`, `icy-genre`, ...
headers as tags. Latin-1 titles from old servers are converted to UTF-8. A dropped connection is opened again
(`reconnect_attempts`, default 5): a file continues where it stopped, a live stream picks up the broadcast.

Local paths may only open local files and URLs only network protocols, so a playlist can not make FFmpeg read
local files. A server that stops answering ends the track with an error after the timeout; stopping or skipping
a track that is still connecting interrupts it. Network files are not measured for ReplayGain unless
`AuGainScanSettings.measure_streams` is set (it downloads the whole file). The release archives use the system's
GnuTLS for https on Linux, and the system's own TLS on Windows (Schannel) and macOS (SecureTransport).

### Playlist files
```c
#include <ffaudio_playlist.h>

int err;
const AuPlaylistFile *pl = au_playlist_read("/music/road trip.m3u8", &err);  // or a station's .pls URL
if (pl) {
    for (int i = 0; i < pl->count; i++) {
        const AuPlaylistEntry *e = pl->entries[i];
        printf("%s (%s, %.0f s)\n", e->path, e->title, e->duration);       // title "", duration -1 when not given
    }
    au_play(pl->entries[0]->path, NULL);
    au_playlist_file_release(pl);
}
```
`.m3u` / `.m3u8` (plain and extended, with `#EXTINF` titles and durations) and `.pls` are read; nothing is played,
the application decides what to do with the entries. Relative entries are resolved against the playlist's folder or
URL and `file://` URIs become paths. Text that is not UTF-8 is read as Latin-1, as old Windows tools wrote it. An HLS
playlist (`#EXT-X-` lines) is a stream rather than a list, so it gives one entry: itself. A playlist read from a URL
may only list URLs (local paths in it are left out), the same rule the player applies to streams.
`au_playlist_parse()` takes text already in memory. Neither needs `au_init()`.

### Cue sheets and chapters
Albums ripped to one file with a `.cue` sheet, files with an embedded cue sheet, and audiobooks or mixes with
chapters all list tracks inside one file. `au_cue_read()` reads any of them; each track is a range of a file:
```c
#include <ffaudio_playlist.h>

static const AuCueSheet *album;
static int next_track;
static AuPlayOptions *opts;   // one object for every track

static const AuPlayOptions *track_options(const AuCueTrack *t) {
    au_play_options_set_range(opts, t->start_seconds, t->length_seconds);
    au_play_options_set_replaygain(opts, &t->replaygain);   // the sheet's REM REPLAYGAIN_* values, if any
    return opts;
}

// in on_event, case AU_EVENT_PREPARE_NEXT:
if (next_track < album->count) {
    const AuCueTrack *t = album->tracks[next_track++];
    au_queue(t->path, track_options(t));
}

opts = au_play_options_create();
album = au_cue_read("/music/Album/album.cue", NULL);   // or the .flac / .m4b itself
const AuCueTrack *first = album->tracks[next_track++];
au_play(first->path, track_options(first));            // on_event uses opts only once this has posted the track
printf("%d. %s - %s\n", first->number, first->performer, first->title);
// au_cue_release(album) once nothing uses its strings any more (the ReplayGain values are copied by au_play())
```
The tracks join without a gap and without a sample missing or doubled. A track starts at its `INDEX 01`; a pregap
(`INDEX 00`) plays at the end of the track before, so the album plays straight through. For an audio file, the
embedded `CUESHEET` tag (FLAC, WavPack, APE) comes first, then a FLAC `CUESHEET` block, then chapters (M4B/M4A,
Matroska, MP3 `CHAP` frames). A sheet written for a `.wav` that was later encoded finds the `.flac` (or `.wv`, `.ape`,
...) next to it. `au_playlist_read()` refuses cue sheets (`AU_ERR_UNSUPPORTED`), as their lines are not paths.

### Playlists and the play queue
`AuPlaylist` is a list you keep in order; `AuPlayQueue` says what plays and what comes next. Neither plays anything:
the queue tells you what to `au_queue()`, and you tell it what started.
```c
#include <ffaudio_playlist.h>

static AuPlayQueue *q;
static int32_t queued_handle;
static int64_t queued_id;

static void queue_next(void) {   // on AU_EVENT_PREPARE_NEXT, and after changing the queue
    const AuPlaylistEntry *e = au_play_queue_peek_next(q);
    if (!e || e->id == queued_id) return;
    AuPlayOptions *o = au_play_options_create();
    au_play_options_set_range(o, e->start_seconds, e->length_seconds);   // a cue track's range
    au_play_options_set_replaygain(o, &e->replaygain);                   // none: the cache, then the tags
    queued_handle = au_queue(e->path, o);
    queued_id = e->id;
    au_play_options_free(o);
}

// in on_event:
//   AU_EVENT_PREPARE_NEXT:  queue_next();
//   AU_EVENT_TRACK_STARTED: if (ev->handle == queued_handle) { au_play_queue_set_current(q, queued_id); queued_id = 0; }

AuPlaylist *album = au_playlist_create();
au_playlist_add(album, -1, "/music/a.flac");                 // ids name the entries from now on
au_playlist_add(album, -1, "/music/b.flac");
au_playlist_sort(album, AU_SORT_TITLE, false);               // stable; or your own order with au_playlist_set_order()

q = au_play_queue_create();
au_play_queue_set_shuffle(q, true);
au_play_queue_set_playlist(q, album, 0);                     // a copy, with the same ids
au_playlist_add(au_play_queue_up_next(q), 0, "/music/request.flac");   // "play next": before the rest
const AuPlaylistEntry *first = au_play_queue_peek_next(q);
queued_id = first->id;
queued_handle = au_play(first->path, NULL);
```
The queue is `history ← current → up next → the queue's playlist`. Up next holds explicit picks ("play next" at
its front, "add to queue" at its end): it plays first, is never shuffled, and every entry leaves it when it starts.
The queue's playlist is a copy of yours with the same ids, so its rows can be matched with your playlist's; edit it
with the same `au_playlist_*()` functions (`au_play_queue_playlist()`). Shuffle plays it in a random order from the
current entry on; entries added while shuffled get a random place among those not played yet; turning shuffle off
continues from the current entry in your order, and sorting while shuffled keeps the shuffled order until then.
`au_play_queue_keep_order()` makes a shuffled order your order. Repeat all plays the same order again. A skip
button calls `au_skip()` (the queued entry takes over, crossfaded); `au_play_queue_previous()` goes back through
what was heard, and `au_play_queue_set_playlist(q, list, id)` starts another playlist at an entry (up next and the
history stay, unless `au_play_queue_set_clear_on_new_playlist()`). Entries carry a key of yours (`user_key`, e.g.
a database id) for everything ffaudio does not know about them; sort by it with `au_playlist_sort_with()`. A list
or queue is used by one thread at a time (e.g. handle events with `au_poll_event()` on the UI thread).

### 5. ReplayGain and metadata
```c
const AuReplayGainSettings rg = {
    .mode = AU_REPLAYGAIN_ALBUM,    // or AU_REPLAYGAIN_TRACK; each falls back to the other gain
    .preamp_db = 0.0,               // added to tagged gains
    .fallback_gain_db = -6.0,       // files without tags
    .prevent_clipping = true,       // never push the tagged peak past full scale
};
au_set_replaygain(&rg);             // applies to playing tracks with a short ramp

// Gains from your own library database instead of the file's tags (NAN = missing)
AuReplayGain mine = AU_REPLAYGAIN_NONE;
mine.track_gain_db = -7.3f;
mine.track_peak = 0.97f;
AuPlayOptions *opts = au_play_options_create();
au_play_options_set_replaygain(opts, &mine);
au_play("/music/song.flac", opts);

// Tags and format without playing (no au_init() needed)
const AuMediaInfo *info = au_probe("/music/song.flac", NULL);
if (info) {
    printf("%s - %s (%d/%d), %s %d Hz\n", au_media_tag(info, "artist"), au_media_tag(info, "title"),
           info->track_number, info->track_total, info->codec, info->sample_rate);
    if (!isnan(info->replaygain.track_gain_db)) printf("tagged: %.2f dB\n", info->replaygain.track_gain_db);
    au_media_info_release(info);
}

// The same for a playing or queued track (0 = current), from AU_EVENT_TRACK_OPENED on
const AuMediaInfo *now = au_track_info(0);
au_media_info_release(now);

// Cover art: the front cover, else the first picture (or ask for AU_PICTURE_BACK_COVER, ...)
const AuPicture *cover = au_media_picture("/music/song.flac", AU_PICTURE_ANY, NULL);
if (cover) {
    printf("%s, %dx%d, %zu bytes\n", cover->mime, cover->width, cover->height, cover->size);
    // cover->data is the image file as stored (JPEG, PNG, ...): save it, or decode it with your toolkit
    au_picture_release(cover);
}
```
An `AuMediaInfo` is one immutable block: it never changes once made, so it can be kept and read from any thread
until it is released. `info->picture_count` tells whether a file has pictures; they are only read when
`au_media_picture()` asks for one, so probing stays fast. The player shares its own with `au_track_info()` (no copy); a stream's "now playing" change
makes a new one.

ReplayGain 2.0 tags (`REPLAYGAIN_TRACK_GAIN`, `..._PEAK`, `REPLAYGAIN_ALBUM_...`) are read from every format FFmpeg
exposes them for (FLAC/Ogg/Opus comments, ID3v2 TXXX, APEv2, MP4 freeform atoms).

`R128_TRACK_GAIN` / `R128_ALBUM_GAIN` are used when a file has no ReplayGain tags. They are the standard for Opus
(RFC 7845, which asks taggers not to write ReplayGain tags there) but are accepted in any format. ReplayGain 2.0 and
EBU R128 measure loudness the same way (ITU-R BS.1770) and only differ in the target level: -18 LUFS versus
-23 LUFS. R128 gains are therefore raised by 5 dB, so Opus files play as loud as the rest of a library; use
`preamp_db = -5` if you prefer the -23 LUFS level. R128 tags carry no peak, so clipping prevention can not apply
to files that only have R128 tags. ReplayGain 1.0 tags (an older measurement) look the same as 2.0 tags and are
used as they are.

The gain is applied in the mixer as a per-track multiplication of the float samples (not a filter), together with
fades and before the master volume, so changing it never rebuilds a filter graph.
Tag names are FFmpeg's normalized ones (`title`, `artist`, `album`, `album_artist`, `date`, `track`, `disc`, ...);
`au_media_tag()` is case-insensitive and also finds common alternative spellings; `info->tags` has them all.

### Lyrics
```c
const AuLyrics *ly = au_lyrics_read("/music/song.flac", NULL);   // song.lrc next to it, else the tags
if (ly) {
    const int i = au_lyrics_line_at(ly, status.position);         // the line being sung (synced lyrics)
    if (i >= 0) printf("%s\n", ly->lines[i]->text);
    au_lyrics_release(ly);
}
```
A `.lrc` file with the track's name next to it comes first, then the file's lyrics tags (ID3 `USLT`, Vorbis comment
`LYRICS` / `UNSYNCEDLYRICS`, MP4, APEv2, Matroska). Text with LRC times (`[mm:ss.xx]`, several per line, `[offset:]`)
is synced, with its lines in time order; word times (`<mm:ss.xx>`) are taken out. Plain lyrics come split into lines
with no times. ID3 `SYLT` frames are not read yet (FFmpeg does not pass them on). Times count from the start of the
file, not of a cue track in it.

### 6. Measuring loudness
Files without ReplayGain/R128 tags (most libraries) can be measured with `ffaudio_loudness.h`. It is separate from
playback: no `au_init()` needed, it can run in background threads while music plays, and it only reads files. Store
the results in your own database and hand them back with `au_play_options_set_replaygain()`.
```c
#include <ffaudio_loudness.h>

AuLoudness track[N], album;
AuLoudnessMeter *all = NULL;
for (int i = 0; i < N; i++) {                                  // or each on a thread of its own
    AuLoudnessMeter *m;
    if (au_loudness_measure(album_files[i], NULL, &m) != AU_OK) continue;   // AU_ERR_FILE, AU_ERR_CANCELLED, ...
    au_loudness_result(m, &track[i]);
    if (!all) all = m;
    else { au_loudness_merge(all, m); au_loudness_meter_free(m); }
}
au_loudness_result(all, &album);                               // gated over all tracks together
au_loudness_meter_free(all);

// track[i].integrated_lufs, .loudness_range_lu, .true_peak, .sample_peak,
//         .replaygain_gain_db (re -18 LUFS), .r128_gain_db / .r128_gain_q78 (re -23 LUFS)

AuReplayGain rg = au_loudness_to_replaygain(&track[0], &album);   // save it with the track...
AuPlayOptions *opts = au_play_options_create();                   // ...and use it when playing
au_play_options_set_replaygain(opts, &rg);
au_play(album_files[0], opts);
```
The measurement follows ITU-R BS.1770-4 / EBU R128 (K-weighting at any sample rate, 400 ms gating blocks with
the -70 LUFS absolute and -10 LU relative gates, EBU Tech 3342 loudness range, 4x oversampled true peak,
surround channels weighted +1.5 dB) and agrees with FFmpeg's `ebur128` filter. A progress callback in
`AuLoudnessOptions` reports the position and can cancel a measurement; `skip_true_peak` makes it faster. It runs at a
few hundred times real time per thread. Meters merge exactly, in any order, so an album's tracks can be measured in
parallel. `au_loudness_analyze()` measures a single file in one call. `tests/loudness_scan.c` is a small command-line
example (`loudness_scan [-t] [-c] files...`).

#### ReplayGain cache
Instead of passing `au_play_options_set_replaygain()` every time, put the values in ffaudio's ReplayGain cache: a
persistent key-value store from path to `AuReplayGain`, kept per user and shared by every program that uses
ffaudio, so values measured once are there in every later run.

| Platform | File |
|---|---|
| Linux / BSD | `$XDG_DATA_HOME/ffaudio/replaygain.cache` (default `~/.local/share/ffaudio/replaygain.cache`) |
| macOS | `~/Library/Application Support/ffaudio/replaygain.cache` |
| Windows | `%LOCALAPPDATA%\ffaudio\replaygain.cache` |
| Others (Android, iOS) | none: memory only, unless `au_gain_cache_set_file()` names a file (since 4.3) |

`au_gain_cache_set_file()` selects another file (or `""` for memory only). Every change is appended to the file
right away as one line, so nothing is lost if the program crashes; it is read on first use and compacted when it has
grown with superseded lines. The folder is only created on the first write.

Several programs can use the file at the same time: every write takes a lock (a `.lock` file next to it), a
compaction first reads what the others appended, and an append follows a file another program has replaced.
`au_gain_cache_reload()` picks up what the others wrote. A cache file of a later format is not read or written.
ffaudio never tracks, checks or modifies the media files: paths are plain strings, and keeping them current is up
to the application (`au_gain_cache_foreach()` + `au_gain_cache_remove()` to drop entries for deleted files).

When a track starts, its path is looked up and a cached entry is used instead of the file's tags
(order: `au_play_options_set_replaygain()` > cache > tags). Setting or removing an entry also updates tracks that are
already queued or playing, so a value may arrive after the track was queued.

#### Measuring in the background
ffaudio fills the cache itself on low-priority worker threads; the application only says what is coming:
```c
const AuReplayGainSettings rg = {
    .mode = AU_REPLAYGAIN_TRACK,
    .fallback_gain_db = -6,
    .measure_missing = true,       // a starting track with no value at all is measured right away
    .measure_wait_seconds = 0,     // ...and its start waits up to 0.5 s (the default) for the result
};
au_set_replaygain(&rg);

// in on_event, case AU_EVENT_TRACK_STARTED:
//   keep the next part of the playlist measured; cached, queued and running paths are skipped,
//   so re-sending the window every time is cheap
au_gain_scan_request(next_ten_paths, 10, AU_SCAN_PREFETCH);

// A whole album, so album gains are stored as well
au_gain_scan_request_album(album_paths, n, AU_SCAN_PREFETCH);
```
- **Prefetch** covers the normal flow and skips within the window: the values are in the cache before the
  tracks start.
- **Misses** (a track picked out of order, a new playlist): with `measure_missing` the player moves that file to
  the front of the queue and holds its start until the value is there, at most `measure_wait_seconds`. Most songs
  are measured in well under that. If the wait runs out, the track starts at `fallback_gain_db` and the measured
  value is faded in over 2 s instead of jumping.
- `AU_SCAN_URGENT` puts requests before everything else (newest first); `au_gain_scan_cancel()` drops
  the application's queued requests when the playlist changes; `au_gain_scan_pending()` reports progress.
- `au_set_gain_scan()` sets the number of worker threads (default 2) and an optional `on_cached`
  callback, which runs on a worker thread. `au_gain_scan_stop()` stops them; they start again on demand.
- `au_gain_cache_scan()` is the synchronous version for tools and batch jobs.

The cache and the queue work without `au_init()`, survive `au_shutdown()`, are thread-safe, and paths are
compared as exact strings (pass them the same way every time, e.g. always absolute).

### Level meters and spectrum
```c
#include <ffaudio_meters.h>

// On a UI timer, 30 to 60 times a second
AuLevels lv;
au_get_levels(0.05, &lv);                       // the last 50 ms heard
for (int c = 0; c < lv.channels; c++)
    draw_meter(c, lv.peak[c], lv.rms[c]);       // linear, 1.0 = full scale; add your own ballistics

AuSpectrum *sp = au_spectrum_create(2048);      // once per visualizer
float mags[2048 / 2 + 1], bars[32];
int rate;
au_spectrum_read(sp, -1, mags, 2048 / 2 + 1, &rate);   // all channels; bin k is k * rate / 2048 Hz
au_spectrum_bands(mags, 2048, rate, 30, 16000, bars, 32);   // 32 log-spaced bars
au_spectrum_free(sp);
```
They show the music, not the volume knob: the mix after ReplayGain, fades and crossfades, before the master volume and
mute, and silence while paused or when nothing plays. What they read is what is being heard (the device's latency is
taken off). The audio callback copies the mix into a history buffer without ever waiting; readers copy from it and
check nothing was overwritten meanwhile, so any thread can read, as often as it likes. The first call turns this on;
programs that never call them pay nothing. The FFT runs on the thread that calls `au_spectrum_read()`.

### Decoded audio and waveforms
The decoder helper (`ffaudio_decoder.h`) hands a file to the application instead of the speakers, as float samples
in the format asked for, without the player and without `au_init()`:
```c
#include <ffaudio_decoder.h>

AuDecodeOptions *o = au_decode_options_create();
au_decode_options_set_format(o, 2, 48000);               // 0 = the file's own
au_decode_options_set_range(o, 60.0, 30.0);              // half a minute from 1:00, exact to the sample
AuDecoder *d = au_decoder_open("/music/song.flac", o, NULL);
au_decode_options_free(o);
float buf[4096 * 2];
int n;
while (d && (n = au_decoder_read(d, buf, 4096)) > 0) write_out(buf, n);   // n frames, interleaved
au_decoder_close(d);

const AuWaveform *w = au_waveform_analyze("/music/song.flac", NULL, 800, NULL, NULL, NULL);
for (int i = 0; w && i < w->count; i++) draw_bar(i, w->min[i], w->max[i]);
au_waveform_release(w);
```
What comes out is the file as decoded: the player's ReplayGain, volume, filters and speed are not applied (the
decode options have their own filters). Encoder delay and padding are removed, seeks are exact, URLs work (with
`au_decoder_interrupt()` from another thread to end a read that waits for the network), and chained Ogg files come
out in one format. The waveform is the lowest and highest sample and the RMS level of equal slices of a file, over
all channels (1 channel in the options gives the mono mix's); a range in the options gives a cue track's.

### Audio fingerprints
`au_fingerprint_analyze()` (in `ffaudio_decoder.h`, since 4.3) makes the Chromaprint fingerprint of a file or URL,
the same one Chromaprint's `fpcalc` makes and AcoustID looks up. By default it covers the first two minutes
(`AU_FINGERPRINT_ACOUSTID_SECONDS`, what AcoustID expects); 0 takes the whole file, and a range in the decode options
gives a cue track's:
```c
const AuFingerprint *fp = au_fingerprint_analyze("/music/song.flac", NULL, AU_FINGERPRINT_ACOUSTID_SECONDS,
                                                 NULL, NULL, NULL);
// AcoustID (needs your application's client key; ffaudio makes no requests itself):
// https://api.acoustid.org/v2/lookup?client=<key>&meta=recordings&duration=<round(fp->duration)>&fingerprint=<fp->text>

double score, offset;   // two files of the same recording? (the raw hashes, compared locally)
if (au_fingerprint_compare(fp, other, 10.0, &score, &offset) == AU_OK && score > 0.9)
    printf("same recording, %+.1f s apart\n", offset);
au_fingerprint_release(fp);
```
The score is the share of matching bits where the two line up best, shifted by up to the given seconds: about 0.5
for unrelated audio, 0.9 and more for the same recording, also at another sample rate or bit rate. Like the waveform,
it decodes the whole range on the calling thread: call it from a worker thread (it may run on several at once),
with a progress callback that can cancel.

### 7. Surround files and the output format
By default the output uses the device's own channel count and sample rate. Files with more channels than the
output are mixed down; files with fewer are spread onto the matching speakers.
```c
// Force stereo (or 6 for 5.1, ...) and/or a sample rate; 0 keeps the device's preference. The device is opened
// again in the new format; AU_EVENT_DEVICE reports it
au_set_output_format(2, 48000);

au_set_downmix(AU_DOWNMIX_FULL_LEVEL, NULL);   // default: standard matrix at full level, like mpv
au_set_downmix(AU_DOWNMIX_NORMALIZED, NULL);   // scaled so it can never clip (~7.7 dB quieter for 5.1)
au_set_downmix(AU_DOWNMIX_CUSTOM,              // your own filters on the original channels, e.g. headphones:
               "sofalizer=sofa=/usr/share/sofa/hrtf.sofa");   // (needs FFmpeg built with libmysofa)
au_set_downmix(AU_DOWNMIX_CUSTOM,              // or a matrix that keeps the LFE
               "pan=stereo|FL=FL+0.707*FC+0.707*SL+0.5*LFE|FR=FR+0.707*FC+0.707*SR+0.5*LFE");
```
The standard matrix (ITU-R BS.775) puts the centre and surrounds in at -3 dB and drops the LFE.

Mono and stereo files on a surround output play on the front left and right speakers by default. To use every
speaker:
```c
au_set_upmix(AU_UPMIX_SURROUND, NULL);          // FFmpeg's surround filter: centred sound to the centre, ambience
                                                // to the surrounds, bass to the LFE
au_set_upmix(AU_UPMIX_CUSTOM, "surround=lfe=0"); // or your own filters (a pan matrix, other surround options)
au_set_upmix(AU_UPMIX_NONE, NULL);              // back to the default
```

### Rendering into your own audio output
With the hint `AU_HINT_OUTPUT` set to "application" before `au_init()`, ffaudio opens no device: the application takes
the finished mix, as interleaved float in the format of each call (the first call opens the output in it, another
format switches to it):
```c
au_set_hint(AU_HINT_OUTPUT, "application");
au_init("My Game", NULL, NULL);
au_play("/music/song.flac", NULL);

// Real time, from the application's audio callback: returns at once, never waits for decoding or I/O
void audio_callback(float *out, int frames) {
    au_render(out, frames, 2, 48000);   // silence for what is not decoded yet, as a device underrun would be
}
au_set_render_latency(0.040);           // the application's own buffering, so positions and meters match what is heard

// Or as fast as decoding goes (exports, processing): waits for decoding instead of rendering silence
float buf[4096 * 2];
int n;
while ((n = au_render_offline(buf, 4096, 2, 44100)) > 0) write_out(buf, n);   // 0 when the queue has played out
```
Everything the player does is in the mix: gapless joins, crossfades, ReplayGain, filters, speed, volume, the meters,
events. `au_render_offline()` first lets the control thread handle every earlier command (and what callbacks did in
reply, such as an `au_queue()` on `AU_EVENT_PREPARE_NEXT`), so the same commands give the same output, sample for
sample, whatever the buffer sizes. `examples/render_wav.c` exports a queue to a WAV file this way, and the Python
bindings' `examples/export_wav.py` does the same. One thread renders at a time; the device functions
(`au_set_device()`, `au_set_output_format()`) return `AU_ERR_UNSUPPORTED` in this mode.

### 8. Shut down
```c
au_shutdown();   // not from on_event; au_init() may be called again afterwards
```

## Bindings and a player
`bindings/csharp` has .NET bindings for every public header (`net8.0` and newer; [its README](bindings/csharp/README.md)),
the successor of the separate FFAudioSharp project. `dotnet add package Odalith.FFAudioSharp` (4.1.0 and newer)
brings the native libraries for Windows, Linux and macOS along:
```csharp
FFAudio.Init("My Player");
FFAudio.Play("/music/song.flac");
await foreach (var e in FFAudio.ReadEventsAsync(token))
    if (e is TrackEndedEvent { Error: not ResultCode.Ok } failed) Console.WriteLine("could not play: " + failed.Message);
```
`bindings/python` has bindings for every public header (ctypes, nothing to compile; [its README](bindings/python/README.md)),
on PyPI from 4.2 with the libraries inside: `pip install ffaudio`.
```python
import ffaudio
ffaudio.init("My Player")
ffaudio.play("/music/song.flac")
match ffaudio.wait_event(5.0):
    case ffaudio.TrackEnded(error=err, message=msg) if err:
        print("could not play:", msg)
```
`player/` is a terminal music player built on them with Textual. It has a queue with playlists, cue sheets and
streams, gapless playback and crossfades, ReplayGain with a loudness target, a live graphic EQ and headphone
correction, level meters and a spectrum, and cover art. It is a complete program and an example of ffaudio in use
([its README](player/README.md)). Both ship with each release:
`pip install -r player/requirements.txt`, then `python3 player/run.py ~/Music`.

## Audio processing chain
What happens to the audio of a track, in order, and which setting acts where. Everything after the decoder is 32-bit
float, so nothing clips before the last step.

```
file / stream
  → demuxer → decoder                      the file's own rate, channel layout and sample format
  → range and seek trim                    au_play_options_set_range(), au_seek(): cut to the exact sample
  → source filters                         au_set_source_filters(), at the file's own format (e.g. declip)
  → downmix / upmix                        au_set_downmix(), au_set_upmix(): to the output's channel count
  → resampler → float                      to the output rate (soxr when available), au_set_output_format()
  → speed                                  au_set_speed() (atempo, or tape-style resampling)
  → the track's filters                    au_play_options_set_filters(), au_set_track_filters()
  → global filters                         au_set_filters(): the ffaudio_filters.h helpers (EQ, limiter, ...)
  → ring buffer                            about 0.5 s per track, filled by the track's own thread
── mixer (the device's audio callback, or au_render()) ──
  → ReplayGain gain                        au_set_replaygain(), au_play_options_set_replaygain(), the cache
                                           (prevent_clipping lowers it so the tagged peak stays at full scale)
  → fades and crossfades                   au_set_crossfade(), au_play_options_set_fade_in()
  → the tracks summed                      during a crossfade, the outgoing and the incoming track
  → pause fade                             au_pause(), with AuCrossfade.on_pause
  → level meters, spectrum                 au_get_levels(), au_spectrum_read(): what follows is not in them
  → volume, mute                           au_set_volume() (0..2), au_set_muted(); 10 ms ramps
  → clamp to full scale, dither            to the device's sample format (TPDF dither for integer formats)
  → SDL → output device                    au_set_device(); SDL converts if the device differs
    (or the application, au_render*())     in the format of each call
```

So:
- Filters (an equalizer, a limiter) see each track before ReplayGain, fades and the volume: a filter's level depends
  on the file, not on the volume knob, and a limiter in the filters does not catch what ReplayGain or a volume above
  1 add later. Those are clipped at full scale by the last step.
- Source filters see the samples as stored; every later filter sees the output's rate and channels.
- The meters show the music after ReplayGain and fades (silent while paused), before the volume knob.
- The decoder helper (`au_decoder_read()`, `au_waveform_analyze()`) is not the player: it goes demuxer, decoder,
  trim, resampler, its own filters, and hands that out, with none of the settings above.

## Events and threads
- `on_event` runs on ffaudio's control thread, one event at a time, never on the audio callback. Without it, events
  are queued for `au_poll_event()` / `au_wait_event()` (4096 at most; when the queue is full, log events are dropped
  first and `AU_EVENT_OVERFLOW` says how many).
- No `au_*` function waits for the control thread, so every one may be called from `on_event` (except
  `au_shutdown()`, which returns `AU_ERR_WRONG_THREAD` there); what it changes comes as later events.
- Some calls do slow work on the calling thread: they open or read files (`au_probe()`, `au_media_picture()`,
  `au_cue_read()`, `au_playlist_read()`), or measure them (`au_loudness_*()`, `au_gain_cache_scan()`). Called from
  `on_event` they hold up the control thread and with it every other event; call them from a thread of your own.
- `AU_EVENT_TRACK_ENDED` comes exactly once for every handle returned by `au_play()` / `au_queue()`.
- Custom fade curves (`AuFadeCurveFn`) are sampled on the control thread when the fade is set up, never on the
  audio callback.
- With the application output, the thread that calls `au_render()` is the audio thread: the mixer runs there, under
  the same real-time rules (no waits, allocations or I/O). `au_render()` may be called from a real-time callback;
  `au_render_offline()` waits for decoding and for the control thread, so not from `on_event`.
- ffaudio's threads are its own (POSIX threads, or Windows' threads), not SDL's: SDL's thread hints do not apply to
  them. ffaudio's own mutexes are not recursive.
- Moving from 3.x: [docs/migrating-3-to-4.md](docs/migrating-3-to-4.md) lists every change of 4.0.
- Moving from 2.x: [docs/migrating-2-to-3.md](docs/migrating-2-to-3.md) has the full list of renamed and replaced
  functions (then the 3-to-4 list).

## Memory use
Free what ffaudio returns with ffaudio's functions (`au_media_info_release()`, `au_free_devices()`,
`au_loudness_meter_free()`, `au_fb_free()`, ...), never with your own `free()`: on Windows a program
and a DLL can use different C runtimes, and freeing across them corrupts the heap.

On Linux, a process using ffaudio can appear to grow for a while and then level off. That growth is not a leak.
glibc's `malloc` keeps memory that has been freed, so it can be reused, instead of returning it to the system, and
it keeps a separate pool ("arena") for each thread that allocates. Every pool holds on to its own peak: decoded
audio, packets and filter buffers that were freed long ago still count as resident memory until they are reused.
Once each pool has seen its peak, the total stops growing.

`tests/soak.c` measures this: it plays a music library for hours at 10x speed while changing tracks, seeking,
switching filters, speed and ReplayGain settings, measuring loudness in the background and restarting the player.
In an 8-hour run (8,900 tracks, 35,000 random actions, 9,400 loudness analyses), the memory ffaudio actually uses
stayed at a few MB, while the process' RSS rose to about 145 MB in the first hour and then moved between 110 and
170 MB, without growing, for the remaining seven (2.0.0, with a thread pool per decoder and filter graph, levelled
off at 300-350 MB). A plain player, with one track and no background measurement, needs less.
AddressSanitizer runs of the same test found no leaks.

Network streams are where glibc's defaults cost the most. They read ahead (`AuNetworkSettings.max_buffer_seconds`,
10 s; a hi-res stream over HTTP is several MB per 10 s), and when a program frees blocks that large, glibc raises
its thresholds for giving memory back (the "dynamic mmap threshold"), so its pools keep more and more. With a third
of the tracks streamed over HTTP, 2-hour soak runs with the same seed gave:

| Read-ahead, glibc settings     | RSS at 2 h | Kept by glibc | Trend               |
|--------------------------------|-----------:|--------------:|---------------------|
| 30 s, defaults                 |     272 MB |        310 MB | rising              |
| 10 s (default), defaults       |     240 MB |        169 MB | rising, ~55 MB/hour |
| 10 s, fixed thresholds (below) |      83 MB |         19 MB | flat                |
| 10 s, `MALLOC_ARENA_MAX=2`     |      81 MB |         34 MB | flat                |

"Kept by glibc" is what its pools hold, in use or free; not all of it has to be resident. The memory ffaudio was
using was a few MB in all four.

If the resident size matters (streaming, a small device, a player that runs for weeks), the application can:
- fix glibc's thresholds, which turns the adjustment off and keeps one pool per thread:
  `GLIBC_TUNABLES=glibc.malloc.mmap_threshold=131072:glibc.malloc.trim_threshold=131072` in the environment, or
  `mallopt(M_MMAP_THRESHOLD, 128 * 1024)` and `mallopt(M_TRIM_THRESHOLD, 128 * 1024)` at start-up. This is the
  best choice with network streams;
- limit glibc to a few pools: `MALLOC_ARENA_MAX=2` in the environment, or `mallopt(M_ARENA_MAX, 2)` at start-up
  before any threads are created. Threads then share the pools. With local files only, this cut RSS to about
  94 MB in the 8-hour run;
- call `malloc_trim(0)` now and then, e.g. after a track change, to return free pages to the system (a smaller
  effect: about 130 MB with local files);
- use another allocator (jemalloc, mimalloc, tcmalloc) by linking it or with `LD_PRELOAD`.

All of these change the whole process, which is why ffaudio leaves the choice to the application. Windows and
macOS allocators return memory to the system more readily.

## Architecture
The threads, every lock, condition, semaphore and lock-free channel, the lock order and the hand-offs that must
happen in order are in [docs/threading.md](docs/threading.md), the reference for any change that touches more than
one thread.
```
 app ──au_*()──▶ control thread ──creates/destroys──▶ tracks (one thread each; streams also a reader)
                  │  ▲ events                            │ demux → decode → convert → speed → user graph
                  ▼  │                                   ▼
            mixer slots (current / next / outgoing) ◀── lock-free ring of float frames (~0.5 s per track)
                  │
                  ▼
            mixer (SDL3/SDL2 callback, or au_render()): gapless handover, crossfades, gain ramps, dither
```
- `lib/ffaudio.c`: public API and the control thread; the only place tracks are created, moved and freed. What
  other threads may read about a track (its info, its gain) is published there, so no call waits.
- `lib/events.c`: the event queue behind `au_poll_event()`.
- `lib/track.c`: the per-track worker (and a reader thread for network streams), filter graphs, and the
  non-blocking `track_pull()`.
- `lib/mixer.c`: the mixer, run by the output's callback or `au_render()`. It never blocks, allocates or frees; it
  only posts the control thread's semaphore (which never blocks) when it has an event for it.
- `lib/output.c` and `lib/output.h`: the output backends' table, and the backends: `output_sdl3.c`,
  `output_sdl2.c` and `output_app.c` (`au_render()`, `au_render_offline()`).
- `lib/threads.h`, `threads_posix.c`, `threads_win32.c`: the thread layer (mutexes, conditions, semaphores, threads,
  clocks).
- `lib/fingerprint.c`: Chromaprint fingerprints on the decoder helper.
- `lib/sample_ring.c`: the lock-free ring between a track's decoder and the mixer.
- `lib/filtergraph.c`: the convert graph (decoder format → output format) and the user graph (filters).
- `lib/filters.c`: the filter-string builder (`ffaudio_filters.h`).
- `lib/packet_queue_utils.c`, `lib/decoder_utils.c`: the packet queue (network streams) and the decoder loop, from
  FFplay.

## Testing
`ctest` runs headless suites with SDL's dummy and disk drivers (`FFAUDIO_TEST_BACKEND=application` runs them on the
application output instead, rendered in real time by a test thread; device-only tests skip):
- `test_filters`: filter-string builder, also under a comma-decimal locale
- `test_threads`: the thread layer (locks, timed waits, semaphores, clocks)
- `test_ring`: the lock-free sample ring, on one thread and with a producer and a consumer thread
- `test_basic`: formats, broken files, queueing, pause, seek, stop, looping
- `test_lifecycle`: calls before init, shutdown while playing, re-initialization, the status snapshot, events by
  polling (order, timeouts, overflow, waking on shutdown)
- `test_stress`: random API sequences, a playlist driven entirely from callbacks, rapid track replacement
  (`FFAUDIO_STRESS_SEED`, `FFAUDIO_STRESS_ITERS`)
- `test_loudness`: BS.1770 / EBU R128 measurement against reference signals, album gating, merging meters
  measured in parallel, peaks, cancelling
- `test_gain_cache`: the ReplayGain cache (store, persistence, file format, threads, get-or-scan, priority over
  tags, live updates)
- `test_gain_scan`: the background measurement queue (priorities, de-duplication, albums, cancelling, workers)
  and the player's `measure_missing` / `measure_wait_seconds`
- `test_metadata`: tags, track/disc numbers and ReplayGain/R128 parsing in several formats
- `test_output`: captures the mixed output and checks gapless joins sample by sample, crossfade lengths,
  fades, volume ramps and live filter changes
- `test_network`: streams from a local HTTP server: playing, probing and seeking, errors and timeouts, headers,
  protocol whitelists, live streams, stalls and reconnects, ICY and Ogg titles, playlists over HTTP, measuring
- `test_playlist`: M3U/M3U8/PLS parsing, paths and URLs resolved against the playlist, HLS, legacy encodings
- `test_cue`: cue sheets, embedded sheets and chapters
- `test_render`: the application output: format switches, real time never blocking (with a stalled stream),
  offline output that is the same every run, gapless, seeks, crossfades, latency
- `test_fingerprint`: fingerprints of generated signals at two rates, shifted and unrelated ones, ranges, cancelling,
  threads, and agreement with `fpcalc` when it is installed
- `test_races` (chaos builds only): one test per race in docs/threading.md's history, each forcing its delay

`golden_render <fixture-dir> <out.f32> [reference.f32]` (not a CTest) renders a fixed queue of tracks
without anything depending on timing, so a render from before a change can be compared with one after it.

`scripts/dev/` has the development workflow:
- `build_all.sh` builds release, ASan, TSan and chaos trees, an SDL2 tree and one without SDL (`app`).
- `run_all.sh` runs every suite: the SDL3 trees on the system's SDL3, the SDL2 tree against a given SDL2 build.
- `chaos_campaign.sh` runs the suites under chaos delays (see docs/threading.md).
- `golden.sh <git-ref>` compares the golden render with that of an earlier version.
- `rt_lint.sh` checks the audio callback's code against the real-time rules.
- `check_symbols.sh` compares the exported functions with `abi/ffaudio.symbols`.
- `lock_scan.py` lists nested lock acquisitions.

All suites are run under AddressSanitizer and ThreadSanitizer (`-DFFAUDIO_SANITIZER=thread`, with
`tests/tsan.supp` for FFmpeg's uninstrumented internals). `manual_player` plays a folder, a cue sheet (or an audio
file with one inside, or with chapters) or a URL on real hardware for listening tests (Linux, Windows and macOS); started
without arguments it prints its options. `scripts/make_cue_album.sh <album-dir> <out-dir> [rate]` makes a test album for that from an
album's tracks: one FLAC image (tracks at another sample rate are resampled) and its `album.cue`; the album's files are
only read.

### Timing on GitHub's macOS runners
GitHub's macOS runners are virtual machines whose timers wake threads far too late. CI's "Timer jitter" step
(`tests/timer_jitter.c`, not a CTest) measures it before the tests; 400 sleeps of 5 ms each, late by:

| Machine | typical | worst | more than 20 ms late | wake after a signal |
|---|---|---|---|---|
| Linux runner (4 CPUs) | 0.09 ms | 2.9 ms | 0 | under 1 ms |
| Windows runner (4 CPUs) | 0.5 ms | 1.3 ms | 0 | under 1 ms |
| A real Intel Mac (2012, macOS 10.15) | 2.5 ms | 12 ms | 0 | under 0.1 ms |
| macOS VM, arm64 (`macos-15`, 3 CPUs) | 14.5 ms | 30 ms | 102 | under 4 ms |
| macOS VM, Intel (`macos-15-intel`, 4 CPUs) | 27 ms | 95 ms | 240 | under 10 ms |

Waking a thread with a signal is fine everywhere; only waits with a time limit are late. On those VMs that means:
- SDL's dummy and disk drivers, which every playback test uses, pace each callback with a sleep, so the audio clock
  runs slower than real time (even a real Mac's 2.5 ms of timer slack makes it a few percent slow, steadily).
- ffaudio's decoder refills a track's ring on a timer, as the audio callback must not make system calls to signal
  it. In normal playback that sleep is measured against 0.25 s of buffered audio, so even 95 ms late is harmless;
  right after a seek or a format change it polls every 10 ms for the old audio to be dropped, and there a late
  wake shows up as one callback of silence.
- The control thread wakes late, so more messages and mixer events pile up at each wake: an ordering bug that
  could not happen on a fast machine did there (`AU_EVENT_TRACK_STARTED` before `AU_EVENT_TRACK_OPENED`, now
  fixed and pinned by `race_opened_before_started`).

`test_output` (CTest #7) is the most exposed: it captures real-time output and compares it sample by sample. Its
checks allow for silence at a seek point, for the reference of the resampled-ranges test having an underrun (it
is captured again), and for the brief cancelling of two tones in a crossfade, but a crossfade or a join can still
show a few milliseconds of silence on those VMs. `test_network`'s stall test waits for the stall itself instead of
assuming a real-time clock.

So a macOS-only failure in CI is not a bug until it is understood: compare that run's "Timer jitter" numbers, and
run the test on a real Mac. Failures are not retried automatically on purpose: a test that fails now and then is
how the event-order bug above was found.

## Roadmap
- [x] ReplayGain / R128 read from tags automatically (track/album mode, preamp, clipping prevention)
- [x] Metadata API and probing a file without playing it
- [x] Embedded cover art
- [x] Playlist files (.m3u, .m3u8, .pls)
- [x] Playlists and a play queue: up next, shuffle that keeps your order, repeat, history (4.2)
- [x] Waveform data for seek bars (min/max/RMS per slice of a file; 4.2). Not cached yet
- [x] Lyrics: lyrics tags and `.lrc` files next to the track, with timed lines (4.2). ID3 `SYLT` not yet
- [ ] Silence-aware crossfades and "skip silence": each track's real start and end (from the analysis), for
  crossfades that start where the music fades, tighter gapless albums, and podcasts
- [ ] OS media controls (MPRIS on Linux, System Media Transport Controls on Windows, Now Playing on macOS): media
  keys, lock screen and taskbar, headset buttons
- [ ] Bit-perfect / exclusive output (WASAPI exclusive, Core Audio integer and hog mode, ALSA `hw:`), with native
  backends; native DSD (DoP) after that
- [x] Audio fingerprints (Chromaprint, LGPL) for identifying tracks with AcoustID / MusicBrainz, and finding
  duplicates locally (4.3). The AcoustID request is the application's
- [x] Level meters and spectrum
- [x] Measure R128 / ReplayGain values for files (loudness analysis; read only)
- [x] Playback speed (tempo with and without pitch change)
- [x] Network streams: HTTP(S) files, HLS, Icecast/SHOUTcast with "now playing", buffering, reconnects
- [x] Cue sheets and chapters, sample-exact gapless playback of track ranges inside one file
- [x] Verified multichannel (5.1/7.1) playback, configurable downmixing and upmixing
- [x] Device added/removed notifications for the application
- [x] Decoded audio for the application: the decoder helper, a file or stream to float samples in the format asked
  for, without the player (4.2)
- [x] The player rendering into the application's own audio output (`au_render()` from its audio thread instead of
  SDL's callback, with gapless, crossfades, ReplayGain, filters and meters; also faster than real time, offline; 4.3)
- [x] SDL3 port, linked into the release builds (4.3); SDL2 stays a build option
- [ ] Native audio backends instead of SDL (the output backends' table leaves room for them)
- [x] Release binaries for Linux, Windows and macOS (Intel and Apple silicon)
- [x] Linux arm64 release archives and NuGet runtime (4.2)
- [x] Test macOS (Intel on real hardware; Apple silicon in CI only so far)
- [ ] Test Android and iOS
- [x] C# bindings for this API (`bindings/csharp`, replacing the separate FFAudioSharp project)
- [x] A NuGet package that bundles the native libraries (`Odalith.FFAudioSharp`, from 4.1.0)
- [x] Python bindings on PyPI (`pip install ffaudio`), published with each release (4.2)

Note: this project is not affiliated with FFmpeg, FFplay, or their authors.
