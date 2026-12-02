"""Render files through ffaudio into a 16-bit WAV, as fast as decoding goes (the application output and
render_offline()): gapless joins and a 2 s crossfade included.

    python3 export_wav.py out.wav file1 [file2 ...]
"""
import array
import sys
import wave

import ffaudio

CHANNELS, RATE = 2, 48000


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    out_path, files = argv[1], argv[2:]
    ffaudio.set_hint(ffaudio.HINT_OUTPUT, "application")
    ffaudio.init("export_wav")   # events are polled below
    ffaudio.set_crossfade(ffaudio.Crossfade(on_track_end=ffaudio.Fade(seconds=2.0)))
    ffaudio.play(files[0])
    queued = 1
    frames = 0
    with wave.open(out_path, "wb") as w:
        w.setnchannels(CHANNELS)
        w.setsampwidth(2)
        w.setframerate(RATE)
        while True:
            # Between renders: the next file goes in when the player asks for it, so it follows without a gap
            while (e := ffaudio.poll_event()) is not None:
                if isinstance(e, ffaudio.PrepareNext) and queued < len(files):
                    ffaudio.queue(files[queued])
                    queued += 1
            chunk = ffaudio.render_offline(4096, CHANNELS, RATE)
            pcm = array.array("h", (max(-32768, min(32767, round(v * 32767))) for v in chunk))
            w.writeframes(pcm.tobytes())
            frames += len(chunk) // CHANNELS
            if len(chunk) < 4096 * CHANNELS:
                break   # the last file has ended
    ffaudio.shutdown()
    print(f"{out_path}: {frames / RATE:.2f} s")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
