// Smoke test of a packed Odalith.FFAudioSharp (nuget.yml): the bindings find the package's own native libraries,
// and they work: probing, loudness, a filter, playback to the end (SDL_AUDIODRIVER=dummy). Writes its own WAV, so it
// needs no test files. Exit code 0 = passed.

using System.Runtime.InteropServices;
using FFAudioSharp;

if (!string.IsNullOrEmpty(Environment.GetEnvironmentVariable("FFAUDIO_LIBRARY")))
{
    Console.Error.WriteLine("FFAUDIO_LIBRARY is set: this test is about the package's own libraries");
    return 2;
}

// A native library that blocks (sdl2-compat waiting on a message box for a click once hung this for hours): fail
// within 90 s instead. FailFast, as an ordinary exit could wait for the very lock a hanging DLL load holds.
var step = "loading the library";
new Thread(() =>
{
    Thread.Sleep(TimeSpan.FromSeconds(90));
    Environment.FailFast($"package smoke test stuck for 90 s while {Volatile.Read(ref step)}");
}) { IsBackground = true }.Start();

var wav = Path.Combine(Path.GetTempPath(), $"ffaudio-package-smoke-{Environment.ProcessId}.wav");
WriteSine(wav, 44100, 1.5);
try
{
    Console.WriteLine($"ffaudio {FFAudio.Version} on {RuntimeInformation.RuntimeIdentifier}");

    step = "probing";
    var info = FFAudio.Probe(wav);
    Check(info.Codec == "pcm_s16le" && info.SampleRate == 44100 && info.Channels == 2, $"probe: {info.Codec} {info.SampleRate} Hz");
    Check(Math.Abs(info.Duration - 1.5) < 0.01, $"duration {info.Duration}");

    step = "measuring loudness";
    var loudness = Loudness.Analyze(wav);
    Check(!loudness.Silent && loudness.IntegratedLufs < 0, $"loudness {loudness.IntegratedLufs:F2} LUFS");

    using (var fb = new FilterBuilder().AddEqualizer(new Equalizer(), "eq").AddLimiter())
        Check(fb.Filters.Contains("alimiter") && fb.Filters.Contains("equalizer@eq_"), $"filter string built ({fb.Filters.Length} characters)");

    step = "starting the player";
    GainCache.SetFile("");   // memory only: nothing is written to the user's cache
    FFAudio.Init("package smoke test");
    try
    {
        step = "playing";
        var handle = FFAudio.Play(wav);
        TrackEndedEvent? ended = null;
        var deadline = DateTime.UtcNow.AddSeconds(30);
        while (ended == null && DateTime.UtcNow < deadline)
            if (FFAudio.WaitEvent(TimeSpan.FromMilliseconds(200)) is TrackEndedEvent e && e.Handle == handle) ended = e;
        Check(ended != null, "played: TrackEndedEvent within 30 s");
        Check(ended!.Reason == EndReason.Finished, $"ended: {ended.Reason} {ended.Error} {ended.Message}".TrimEnd());
    }
    finally
    {
        step = "shutting down";
        FFAudio.Shutdown();
    }
    Console.WriteLine("package smoke test passed");
    return 0;
}
catch (Exception e)
{
    Console.Error.WriteLine($"package smoke test failed: {e}");
    return 1;
}
finally
{
    File.Delete(wav);
}

static void Check(bool ok, string what)
{
    if (!ok) throw new Exception(what);
    Console.WriteLine($"  ok: {what}");
}

// A 440 Hz sine, 16-bit stereo PCM
static void WriteSine(string path, int rate, double seconds)
{
    var frames = (int)(rate * seconds);
    using var w = new BinaryWriter(File.Create(path));
    w.Write("RIFF"u8); w.Write(36 + frames * 4); w.Write("WAVE"u8);
    w.Write("fmt "u8); w.Write(16); w.Write((short)1); w.Write((short)2); w.Write(rate); w.Write(rate * 4);
    w.Write((short)4); w.Write((short)16);
    w.Write("data"u8); w.Write(frames * 4);
    for (var i = 0; i < frames; i++)
    {
        var s = (short)(Math.Sin(2 * Math.PI * 440 * i / rate) * 0.5 * short.MaxValue);
        w.Write(s); w.Write(s);
    }
}
