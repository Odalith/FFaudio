using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using FFAudioSharp.Interop;
using static FFAudioSharp.Interop.Util;

namespace FFAudioSharp;

/// <summary>What to decode and how, for <see cref="Decoder"/> and <see cref="Waveform.Analyze"/>.</summary>
public sealed class DecodeOptions
{
    /// <summary>Channels handed out, 1..8; 0 = the file's own (more are mixed down with FFmpeg's standard matrix).</summary>
    public int Channels { get; set; }
    /// <summary>Sample rate handed out, 8000..384000 Hz; 0 = the file's own.</summary>
    public int SampleRate { get; set; }
    /// <summary>Start this far into the file. Exact to the sample; positions and seeks then count from here.</summary>
    public double StartSeconds { get; set; }
    /// <summary>Decode this long (0 = to the end).</summary>
    public double LengthSeconds { get; set; }
    /// <summary>An FFmpeg filter graph run after the conversion to the format above. null = none.</summary>
    public string? Filters { get; set; }
    /// <summary>Network files: extra request headers, one "Name: value" per line.</summary>
    public string? HttpHeaders { get; set; }

    /// <summary>A native AuDecodeOptions with these values (0 for null options); free it with au_decode_options_free.</summary>
    internal static nint Build(DecodeOptions? options)
    {
        if (options == null) return 0;
        var o = Lib.au_decode_options_create();
        if (o == 0) throw new FFAudioException(ResultCode.NoMemory);
        try
        {
            Check(Lib.au_decode_options_set_format(o, options.Channels, options.SampleRate), "format");
            Check(Lib.au_decode_options_set_range(o, options.StartSeconds, options.LengthSeconds), "range");
            if (options.Filters != null) Check(Lib.au_decode_options_set_filters(o, options.Filters), "filters");
            if (options.HttpHeaders != null) Check(Lib.au_decode_options_set_http_headers(o, options.HttpHeaders), "http headers");
            return o;
        }
        catch
        {
            Lib.au_decode_options_free(o);
            throw;
        }
    }
}

/// <summary>
/// A file or URL decoded to float samples (interleaved) without the player: for export, transcoding, another audio
/// engine or analysis. The player's settings (ReplayGain, volume, its filters) are not applied. Used by one thread at a
/// time; <see cref="Interrupt"/> works from any thread. Works without <see cref="FFAudio.Init"/>.
/// </summary>
public sealed unsafe class Decoder : IDisposable
{
    private nint _decoder;

    /// <summary>Opens the file (blocks while it is opened).</summary>
    /// <exception cref="FFAudioException">File (can not be opened, no audio), Unsupported (a range of a live stream).</exception>
    public Decoder(string path, DecodeOptions? options = null)
    {
        var o = DecodeOptions.Build(options);
        int error;
        try { _decoder = Lib.au_decoder_open(path, o, &error); }
        finally { if (o != 0) Lib.au_decode_options_free(o); }
        if (_decoder == 0) throw new FFAudioException((ResultCode)error, path);
        Channels = Lib.au_decoder_channels(_decoder);
        SampleRate = Lib.au_decoder_sample_rate(_decoder);
    }

    ~Decoder() => Free();

    /// <summary>Channels of the samples handed out (FFmpeg's order: front left, front right, centre, LFE, ...).</summary>
    public int Channels { get; }
    public int SampleRate { get; }

    /// <summary>Seconds in the file (in the range, with one); -1 when unknown.</summary>
    public double Duration => Lib.au_decoder_duration(Handle);

    /// <summary>Seconds into the file (the range) of the next frame read.</summary>
    public double Position => Lib.au_decoder_position(Handle);

    /// <summary>
    /// Decodes into <paramref name="samples"/> (interleaved, a whole number of frames) and returns the frames written; 0 at the
    /// end. Fewer frames than fit is not the end.
    /// </summary>
    public int Read(Span<float> samples)
    {
        var frames = samples.Length / Channels;
        if (frames == 0) throw new ArgumentException("room for at least one frame is needed", nameof(samples));
        int r;
        fixed (float* p = samples) r = Lib.au_decoder_read(Handle, p, frames);
        return Check(r, "decode");
    }

    /// <summary>Continues from this many seconds into the file (the range), exact to the sample.</summary>
    public void Seek(double seconds) => Check(Lib.au_decoder_seek(Handle, seconds), "seek");

    /// <summary>The file's tags and format, without opening it again.</summary>
    public MediaInfo Info()
    {
        var p = Lib.au_decoder_info(Handle);
        if (p == null) throw new FFAudioException(ResultCode.NoMemory);
        try { return MediaInfo.From(p); }
        finally { Lib.au_media_info_release(p); }
    }

    /// <summary>From any thread: the read in progress and every later one fail with Cancelled. Then only Dispose is left.</summary>
    public void Interrupt()
    {
        var d = _decoder;
        if (d != 0) Lib.au_decoder_interrupt(d);
    }

    private nint Handle => _decoder != 0 ? _decoder : throw new ObjectDisposedException(nameof(Decoder));

    private void Free()
    {
        var d = Interlocked.Exchange(ref _decoder, 0);
        if (d != 0) Lib.au_decoder_close(d);
    }

    public void Dispose()
    {
        Free();
        GC.SuppressFinalize(this);
    }
}

/// <summary>A file's outline: the lowest and highest sample and the RMS level of equal slices of it, over all channels.</summary>
public sealed record Waveform(double Duration, double SecondsPerPoint, float[] Min, float[] Max, float[] Rms)
{
    /// <summary>
    /// Decodes a file and reduces it to <paramref name="points"/> slices (1..1000000). Blocks for the whole decode: call it
    /// from a worker thread. <paramref name="progress"/> gets 0..1 (negative when the duration is unknown); false cancels.
    /// </summary>
    /// <exception cref="FFAudioException">As <see cref="Decoder"/>, Cancelled, Unsupported for a live stream.</exception>
    public static unsafe Waveform Analyze(string path, int points = 800, DecodeOptions? options = null, Func<double, bool>? progress = null)
    {
        var o = DecodeOptions.Build(options);
        var handle = progress != null ? GCHandle.Alloc(progress) : default;
        try
        {
            int error;
            var fn = progress != null ? (delegate* unmanaged[Cdecl]<double, void*, byte>)&Call : null;
            var w = Lib.au_waveform_analyze(path, o, points, fn, progress != null ? (void*)GCHandle.ToIntPtr(handle) : null, &error);
            if (w == null) throw new FFAudioException((ResultCode)error, path);
            try
            {
                return new Waveform(w->duration, w->seconds_per_point, new ReadOnlySpan<float>(w->min, w->count).ToArray(),
                                    new ReadOnlySpan<float>(w->max, w->count).ToArray(), new ReadOnlySpan<float>(w->rms, w->count).ToArray());
            }
            finally { Lib.au_waveform_release(w); }
        }
        finally
        {
            if (o != 0) Lib.au_decode_options_free(o);
            if (handle.IsAllocated) handle.Free();
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe byte Call(double fraction, void* user)
    {
        try { return B(((Func<double, bool>)GCHandle.FromIntPtr((nint)user).Target!)(fraction)); }
        catch { return 0; }   // an exception cancels; it must not unwind into native code
    }
}

/// <summary>
/// A recording's audio fingerprint (Chromaprint, the one AcoustID uses). <see cref="Text"/> and <see cref="Duration"/>
/// are what AcoustID's lookup takes
/// (<c>https://api.acoustid.org/v2/lookup?client=&lt;key&gt;&amp;meta=recordings&amp;duration=&lt;round(Duration)&gt;&amp;fingerprint=&lt;Text&gt;</c>);
/// <see cref="Compare"/> finds the same recording in two files locally. Dispose it (or let the finalizer free it).
/// </summary>
public sealed unsafe class Fingerprint : IDisposable
{
    /// <summary>What AcoustID fingerprints (fpcalc's default): the first two minutes.</summary>
    public const double AcoustIdSeconds = 120.0;

    private AuFingerprint* _fp;

    /// <summary>Compressed, base64 (URL-safe): AcoustID's <c>fingerprint</c>.</summary>
    public string Text { get; }
    /// <summary>Seconds in the file (or range); -1 when unknown. AcoustID's <c>duration</c>.</summary>
    public double Duration { get; }
    /// <summary>Seconds of audio the fingerprint covers.</summary>
    public double Seconds { get; }
    /// <summary>Chromaprint's algorithm number.</summary>
    public int Algorithm { get; }
    /// <summary>The raw hashes, one per ~0.124 s.</summary>
    public uint[] Raw { get; }

    private Fingerprint(AuFingerprint* fp)
    {
        _fp = fp;
        Text = Util.Str(fp->text);
        Duration = fp->duration;
        Seconds = fp->seconds;
        Algorithm = fp->algorithm;
        Raw = new ReadOnlySpan<uint>(fp->raw, fp->count).ToArray();
    }

    /// <summary>
    /// The fingerprint of the first <paramref name="maxSeconds"/> of a file or URL (0 = all of it). Blocks for the decode:
    /// call it from a worker thread. <paramref name="progress"/> gets 0..1; false cancels.
    /// </summary>
    /// <exception cref="FFAudioException">As <see cref="Decoder"/>; Cancelled; File when the audio is too short;
    /// Unsupported without Chromaprint.</exception>
    public static Fingerprint Analyze(string path, double maxSeconds = AcoustIdSeconds, DecodeOptions? options = null,
                                      Func<double, bool>? progress = null)
    {
        var o = DecodeOptions.Build(options);
        var handle = progress != null ? GCHandle.Alloc(progress) : default;
        try
        {
            int error;
            var fn = progress != null ? (delegate* unmanaged[Cdecl]<double, void*, byte>)&Call : null;
            var fp = Lib.au_fingerprint_analyze(path, o, maxSeconds, fn, progress != null ? (void*)GCHandle.ToIntPtr(handle) : null, &error);
            if (fp == null) throw new FFAudioException((ResultCode)error, path);
            return new Fingerprint(fp);
        }
        finally
        {
            if (o != 0) Lib.au_decode_options_free(o);
            if (handle.IsAllocated) handle.Free();
        }
    }

    /// <summary>
    /// How alike two fingerprints are: the share of matching bits (0..1; about 0.5 unrelated, 0.9 or more the same
    /// recording) where <paramref name="other"/> matches best, shifted by up to <paramref name="maxOffsetSeconds"/>;
    /// the offset is positive when the same audio comes later in <paramref name="other"/>.
    /// </summary>
    public (double Score, double OffsetSeconds) Compare(Fingerprint other, double maxOffsetSeconds = 10.0)
    {
        ObjectDisposedException.ThrowIf(_fp == null || other._fp == null, this);
        double score, offset;
        Util.Check(Lib.au_fingerprint_compare(_fp, other._fp, maxOffsetSeconds, &score, &offset), "fingerprint compare");
        GC.KeepAlive(other);
        return (score, offset);
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static byte Call(double fraction, void* user)
    {
        try { return Util.B(((Func<double, bool>)GCHandle.FromIntPtr((nint)user).Target!)(fraction)); }
        catch { return 0; }   // an exception cancels; it must not unwind into native code
    }

    private void Free()
    {
        var fp = _fp;
        _fp = null;
        if (fp != null) Lib.au_fingerprint_release(fp);
    }

    /// <summary>Frees the fingerprint.</summary>
    public void Dispose()
    {
        Free();
        GC.SuppressFinalize(this);
    }

    ~Fingerprint() => Free();
}
