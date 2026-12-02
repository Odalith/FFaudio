"""
Tests of the Python bindings (CTest runs them as python_bindings):

    FFAUDIO_LIBRARY=<libffaudio>  FFAUDIO_LAYOUT=<the built tests/layout.c>  FFAUDIO_FIXTURES=<fixture dir>
    SDL_AUDIODRIVER=dummy python3 -m unittest discover -s bindings/python/tests

The layout test is the important one: ctypes takes the struct declarations on trust, and a field out of place
reads garbage without any error.
"""
import ctypes
import math
import os
import subprocess
import sys
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import ffaudio  # noqa: E402
from ffaudio import _native as n  # noqa: E402

FIXTURES = os.environ.get("FFAUDIO_FIXTURES", "")


def fx(name):
    return os.path.join(FIXTURES, name)


def needs_fixtures(test):
    return unittest.skipUnless(FIXTURES and os.path.isdir(FIXTURES), "FFAUDIO_FIXTURES not set")(test)


class Layout(unittest.TestCase):
    @unittest.skipUnless(os.environ.get("FFAUDIO_LAYOUT"), "FFAUDIO_LAYOUT not set")
    def test_every_struct_as_c_lays_it_out(self):
        out = subprocess.run([os.environ["FFAUDIO_LAYOUT"]], check=True, capture_output=True, text=True).stdout
        c = dict(line.rsplit(" ", 1) for line in out.splitlines())
        checked = 0
        for s in n.STRUCTS:
            self.assertEqual(int(c[s.__name__]), ctypes.sizeof(s), f"sizeof({s.__name__})")
            checked += 1

            def walk(cls, prefix, base):
                nonlocal checked
                for name, t in cls._fields_:
                    off = base + getattr(cls, name).offset
                    key = f"{s.__name__}.{prefix}{name}"
                    self.assertEqual(int(c[key]), off, f"offsetof({key})")
                    checked += 1
                    if isinstance(t, type) and issubclass(t, (ctypes.Structure, ctypes.Union)):
                        walk(t, prefix + name + ".", off)

            walk(s, "", 0)
        self.assertEqual(checked, len(c), "layout.c prints something the declarations lack: run make_layout.py")

    def test_every_declared_function_is_in_the_library(self):
        self.assertEqual(n.MISSING, [], "declared in _native.py but not exported by this libffaudio")

    def test_event_has_its_abi_size(self):
        self.assertEqual(ctypes.sizeof(n.AuEvent), 72)


class WithoutPlayer(unittest.TestCase):
    def test_version_and_results(self):
        self.assertTrue(ffaudio.version().startswith("4."))
        self.assertEqual(ffaudio.result_string(ffaudio.Result.ERR_NOT_SAVED), "not saved to the cache file")
        with self.assertRaises(ffaudio.Error) as e:
            ffaudio.set_volume(0.5)   # no player
        self.assertEqual(e.exception.code, ffaudio.Result.ERR_NOT_INITIALIZED)

    def test_filter_builder(self):
        eq = ffaudio.equalizer_defaults()
        eq.gain_db[0] = 3
        fb = ffaudio.FilterBuilder().add_equalizer(eq, name="eq").add_limiter()
        self.assertIn("equalizer@eq_0", fb.string)
        self.assertIn("alimiter", fb.string)
        with self.assertRaises(ffaudio.Error) as e:
            fb.add_stereo(ffaudio.Stereo(width=9))
        self.assertIn("width", str(e.exception))
        self.assertTrue(ffaudio.validate_filters(fb.string))
        self.assertFalse(ffaudio.validate_filters("no_such_filter"))
        self.assertEqual(ffaudio.FilterBuilder().add_equalizer().string, "")   # None = defaults: flat

    def test_parametric_eq(self):
        peq = ffaudio.parametric_eq_parse("Preamp: -6.4 dB\nFilter 1: ON LSC Fc 105 Hz Gain 5.6 dB Q 0.70\n")
        self.assertAlmostEqual(peq.preamp_db, -6.4)
        self.assertEqual(peq.bands[0].type, ffaudio.PeqType.LOW_SHELF)
        with self.assertRaises(ffaudio.Error):
            ffaudio.parametric_eq_parse("Filter 1: ON XX Fc 1 Hz\n")

    def test_playlist_parse(self):
        entries = ffaudio.playlist_parse("#EXTM3U\n#EXTINF:215,Apashe - Majesty\nsongs/a.flac\n",
                                         "/music/lists/mix.m3u8")
        self.assertEqual(entries[0].path, "/music/lists/songs/a.flac")
        self.assertEqual(entries[0].title, "Apashe - Majesty")
        self.assertEqual(entries[0].duration, 215)

    @needs_fixtures
    def test_probe(self):
        m = ffaudio.probe(fx("rg_tagged.flac"))
        self.assertEqual(m.codec, "flac")
        self.assertEqual(m.title, "Test Song")
        self.assertAlmostEqual(m.replaygain.track_gain_db, -6.0)
        with self.assertRaises(ffaudio.Error) as e:
            ffaudio.probe(fx("does_not_exist.flac"))
        self.assertEqual(e.exception.code, ffaudio.Result.ERR_FILE)

    @needs_fixtures
    def test_cue_sheet(self):
        if not os.path.exists(fx("cue_tag.flac")):
            self.skipTest("no cue_tag.flac (made with metaflac, which is not installed)")
        sheet = ffaudio.cue_read(fx("cue_tag.flac"))
        self.assertGreater(len(sheet.tracks), 1)
        t = sheet.tracks[1]
        self.assertGreater(t.start_seconds, 0)
        self.assertEqual(t.play_options().start_seconds, t.start_seconds)

    def test_playlist_and_queue(self):
        pl = ffaudio.Playlist()
        ids = [pl.add(f"/m/{i}.flac", title=f"Track {i}", user_key=f"k{20 - i}") for i in range(10, 0, -1)]
        self.assertEqual(len(pl), 10)
        pl.sort(ffaudio.Sort.TITLE)
        self.assertEqual([e.title for e in pl][:3], ["Track 1", "Track 2", "Track 3"])
        pl.sort_by(lambda e: e.user_key)
        self.assertEqual(pl[0].user_key, "k10")
        self.assertEqual(pl.copy().ids, pl.ids)
        q = ffaudio.PlayQueue()
        q.set_shuffle_seed(7)
        q.set_playlist(pl, pl[0].id)
        self.assertEqual(q.current.id, pl[0].id)
        pick = q.up_next.add("/m/pick.flac")
        self.assertEqual(q.peek_next().id, pick)
        self.assertEqual(q.next().id, pick)
        self.assertEqual(q.next().id, pl[1].id)
        self.assertEqual([e.id for e in q.history], [pick, pl[0].id])
        self.assertEqual(q.previous().id, pick)
        q.set_shuffle(True)
        self.assertTrue(q.shuffled)
        self.assertEqual(sorted(e.id for e in q.order), sorted(ids))
        with self.assertRaises(ffaudio.Error):
            q.set_current(123456789)
        self.assertEqual(pl[0].play_options().start_seconds, 0.0)

    def test_lyrics(self):
        l = ffaudio.lyrics_parse("[ti:x]\n[00:02.00]Two\n[00:01.00][00:03.50]Echo <00:01.20>here\n")
        self.assertTrue(l.synced)
        self.assertEqual([(x.time, x.text) for x in l.lines], [(1.0, "Echo here"), (2.0, "Two"), (3.5, "Echo here")])
        self.assertEqual(l.line_at(2.5), 1)
        self.assertEqual(l.line_at(0.5), -1)
        self.assertEqual(l.source, ffaudio.LyricsSource.TEXT)
        plain = ffaudio.lyrics_parse("one\ntwo\n")
        self.assertFalse(plain.synced)
        self.assertEqual(plain.text, "one\ntwo")

    @needs_fixtures
    def test_decoder_and_waveform(self):
        with ffaudio.Decoder(fx("counter_48k.wav"), ffaudio.DecodeOptions(start_seconds=1, length_seconds=1)) as d:
            self.assertEqual((d.channels, d.sample_rate), (2, 48000))
            self.assertAlmostEqual(d.duration, 1.0)
            first = d.read(4)
            self.assertEqual(first[0], 48001 / 8388608)
            self.assertEqual(first[1], -48001 / 8388608)
            self.assertEqual(sum(len(b) for b in d) // 2, 48000 - 4)
            d.seek(0.5)
            self.assertEqual(d.read(1)[0], 72001 / 8388608)
            self.assertEqual(d.info().codec, "pcm_f32le")
        with self.assertRaises(ffaudio.Error) as e:
            ffaudio.Decoder(fx("does_not_exist.flac"))
        self.assertEqual(e.exception.code, ffaudio.Result.ERR_FILE)
        w = ffaudio.waveform(fx("sine_1k_half.wav"), 50)
        self.assertEqual(len(w.max), 50)
        self.assertAlmostEqual(w.max[10], 0.5, places=3)
        calls = []
        with self.assertRaises(ffaudio.Error) as e:
            ffaudio.waveform(fx("long_6s.flac"), 50, progress=lambda f: calls.append(f) or len(calls) < 2)
        self.assertEqual(e.exception.code, ffaudio.Result.ERR_CANCELLED)

    @needs_fixtures
    def test_loudness(self):
        l = ffaudio.loudness_analyze(fx("s44_stereo.flac"))
        self.assertFalse(l.silent)
        self.assertLess(l.integrated_lufs, 0)
        rg = ffaudio.loudness_to_replaygain(l)
        self.assertAlmostEqual(rg.track_gain_db, l.replaygain_gain_db, places=4)


@needs_fixtures
class Fingerprints(unittest.TestCase):
    @needs_fixtures
    def test_fingerprint_and_compare(self):
        try:
            a = ffaudio.fingerprint(fx("long_6s.flac"), max_seconds=0)
        except ffaudio.Error as e:
            if e.code == ffaudio.Result.ERR_UNSUPPORTED:
                self.skipTest("built without Chromaprint")
            raise
        self.assertGreater(len(a.raw), 10)
        self.assertTrue(a.text)
        self.assertAlmostEqual(a.duration, 6.0, delta=0.05)
        b = ffaudio.fingerprint(fx("long_6s.flac"), max_seconds=0)
        score, offset = a.compare(b, 1.0)
        self.assertEqual(score, 1.0)
        self.assertEqual(offset, 0.0)


class ApplicationOutput(unittest.TestCase):
    def tearDown(self):
        try:
            ffaudio.shutdown()
        except ffaudio.Error:
            pass
        ffaudio.set_hint(ffaudio.HINT_OUTPUT, None)

    def test_hint_errors(self):
        with self.assertRaises(ffaudio.Error):
            ffaudio.set_hint("FFAUDIO_NO_SUCH_HINT", "1")
        with self.assertRaises(ffaudio.Error):
            ffaudio.set_hint(ffaudio.HINT_OUTPUT, "speakers")

    @needs_fixtures
    def test_render_offline_a_file(self):
        import array
        ffaudio.set_hint(ffaudio.HINT_OUTPUT, "application")
        ffaudio.init("ffaudio-python-tests")
        with self.assertRaises(ffaudio.Error):
            ffaudio.set_device(None)                    # no device here
        ffaudio.play(fx("join_a.flac"))                 # 1 s at 48 kHz
        total, loud = 0, 0.0
        while True:
            chunk = ffaudio.render_offline(4096, 2, 48000)
            total += len(chunk) // 2
            loud = max([loud] + [abs(v) for v in chunk[:64]])
            if len(chunk) < 4096 * 2:
                break
        self.assertAlmostEqual(total, 48000, delta=2)
        self.assertGreater(loud, 0.01)
        self.assertEqual(len(ffaudio.render_offline(1024)), 0)     # nothing plays any more
        buf = array.array("f", bytes(4 * 480 * 2))
        self.assertEqual(ffaudio.render_into(buf, 2, 48000), 480)  # real time: silence, in full
        st = ffaudio.status()
        self.assertEqual((st.sample_rate, st.channels), (48000, 2))
        ffaudio.set_render_latency(0.05)


class Playback(unittest.TestCase):
    def setUp(self):
        ffaudio.gain_cache_set_file("")   # memory only
        ffaudio.init("ffaudio python tests")

    def tearDown(self):
        ffaudio.shutdown()

    def events_until(self, cls, handle=None, timeout=10.0):
        seen = []
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            ev = ffaudio.wait_event(0.1)
            if ev is None:
                continue
            seen.append(ev)
            if isinstance(ev, cls) and (handle is None or ev.handle == handle):
                return ev, seen
        self.fail(f"no {cls.__name__} within {timeout} s; got {[type(e).__name__ for e in seen]}")

    def test_play_to_the_end(self):
        h = ffaudio.play(fx("s44_stereo.flac"))
        dev, _ = self.events_until(ffaudio.Device)
        self.assertTrue(dev.ok and dev.sample_rate > 0)
        opened, _ = self.events_until(ffaudio.TrackOpened, h)
        self.assertGreater(opened.duration, 0)
        info = ffaudio.track_info(h)
        self.assertIsNotNone(info)
        self.events_until(ffaudio.TrackStarted, h)
        self.assertEqual(ffaudio.status().handle, h)
        ended, _ = self.events_until(ffaudio.TrackEnded, h)
        self.assertEqual(ended.reason, ffaudio.End.FINISHED)
        self.assertEqual(ended.error, 0)

    def test_failure_says_why(self):
        h = ffaudio.play(fx("does_not_exist.flac"))
        ended, _ = self.events_until(ffaudio.TrackEnded, h)
        self.assertEqual(ended.reason, ffaudio.End.ERROR)
        self.assertEqual(ended.error, ffaudio.Result.ERR_FILE)
        self.assertIn("does_not_exist.flac", ended.message)

    def test_options_settings_and_meters(self):
        ffaudio.set_volume(1.5)
        ffaudio.set_crossfade(ffaudio.Crossfade(on_skip=ffaudio.Fade(0.2)))
        ffaudio.set_replaygain(ffaudio.ReplayGainSettings(mode=ffaudio.ReplayGainMode.TRACK, preamp_db=4))
        with self.assertRaises(ffaudio.Error):
            ffaudio.set_volume(2.5)
        with self.assertRaises(ffaudio.Error):
            ffaudio.play(fx("long_6s.flac"), ffaudio.PlayOptions(filters="no_such_filter"))
        h = ffaudio.play(fx("long_6s.flac"), ffaudio.PlayOptions(start_seconds=1, length_seconds=2,
                                                                 filters="volume=0.5"))
        opened, _ = self.events_until(ffaudio.TrackOpened, h)
        self.assertAlmostEqual(opened.duration, 2.0, places=3)
        self.events_until(ffaudio.TrackStarted, h)
        ffaudio.levels(0.05)   # the first call turns the meters on
        time.sleep(0.4)
        st = ffaudio.status()
        self.assertEqual(st.volume, 1.5)
        lv = ffaudio.levels(0.05)
        self.assertEqual(lv.channels, st.channels)
        sp = ffaudio.Spectrum(1024)
        self.assertEqual(len(sp.read()), 513)
        self.assertEqual(len(sp.bands(16)), 16)
        ffaudio.stop()
        self.events_until(ffaudio.TrackEnded, h)


if __name__ == "__main__":
    unittest.main()
