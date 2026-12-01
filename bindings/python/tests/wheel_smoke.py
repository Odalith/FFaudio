"""Smoke test of an installed ffaudio wheel (.github/workflows/pypi.yml): the library inside the package loads, and
probing, decoding, a waveform, a play queue and playback (SDL's dummy driver) work. Writes its own WAV file, so it
needs nothing from the source tree. Run it from a folder where `import ffaudio` finds the installed package, not
bindings/python.
"""
import math
import os
import struct
import sys
import tempfile
import time
import wave

os.environ.setdefault("SDL_AUDIODRIVER", "dummy")

import ffaudio  # noqa: E402
from ffaudio import _native  # noqa: E402

lib_path = getattr(_native.lib, "_name", "")
print("ffaudio", ffaudio.version(), "from", lib_path)
if "_libs" not in lib_path.replace("\\", "/"):
    sys.exit("the library was not the one inside the package")

path = os.path.join(tempfile.mkdtemp(prefix="ffaudio-wheel-"), "sine.wav")
with wave.open(path, "wb") as w:
    w.setnchannels(2)
    w.setsampwidth(2)
    w.setframerate(44100)
    w.writeframes(b"".join(struct.pack("<hh", v, v) for v in
                           (int(12000 * math.sin(2 * math.pi * 440 * i / 44100)) for i in range(44100))))

info = ffaudio.probe(path)
assert info.sample_rate == 44100 and info.channels == 2, info

# A pull request's test build pairs the branch's bindings with the latest release's libraries: what that release does
# not have yet is left out (the bindings load all the same)
major, minor = (int(x) for x in ffaudio.version().split(".")[:2])
new_api = (major, minor) >= (4, 2)
if not new_api:
    print(f"library {ffaudio.version()}: the 4.2 parts are skipped ({len(_native.MISSING)} functions missing)")

if new_api:
    with ffaudio.Decoder(path, ffaudio.DecodeOptions(sample_rate=48000)) as d:
        frames = sum(len(block) for block in d) // d.channels
    assert abs(frames - 48000) < 64, frames

    wf = ffaudio.waveform(path, 10)
    assert abs(wf.max[5] - 12000 / 32768) < 0.01, wf.max

    pl = ffaudio.Playlist()
    pl.add(path, title="Sine")
    q = ffaudio.PlayQueue()
    q.set_playlist(pl)
    entry = q.next()
    assert entry and entry.title == "Sine"
    play_path, options = entry.path, entry.play_options()
else:
    play_path, options = path, None

ffaudio.gain_cache_set_file("")
ffaudio.init("wheel smoke")
h = ffaudio.play(play_path, options)
deadline = time.monotonic() + 30
ended = None
while time.monotonic() < deadline and ended is None:
    ev = ffaudio.wait_event(0.5)
    if isinstance(ev, ffaudio.TrackEnded) and ev.handle == h:
        ended = ev
ffaudio.shutdown()
assert ended is not None and ended.reason == ffaudio.End.FINISHED, ended
print("wheel smoke test: OK")
