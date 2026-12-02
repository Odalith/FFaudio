using System.Text;
using FFAudioSharp.Interop;
using static FFAudioSharp.Interop.Util;

namespace FFAudioSharp;

/// <summary>Where lyrics came from.</summary>
public enum LyricsSource
{
    /// <summary>A .lrc file next to the audio file.</summary>
    LrcFile = 0,
    /// <summary>The file's tags.</summary>
    Tag = 1,
    /// <summary><see cref="Lyrics.Parse"/>.</summary>
    Text = 2,
}

/// <summary>One line: when it is sung (seconds from the start of the file; -1 in lyrics without times) and its text.</summary>
public sealed record LyricsLine(double Time, string Text);

/// <summary>
/// A song's lyrics, synced (LRC times) or plain. <see cref="Read"/> takes a .lrc file next to the audio file first, then
/// the file's tags. Works without <see cref="FFAudio.Init"/>, from any thread.
/// </summary>
public sealed record Lyrics(bool Synced, IReadOnlyList<LyricsLine> Lines, string Text, string Language, LyricsSource Source)
{
    /// <summary>A file's lyrics; null when it has none.</summary>
    /// <exception cref="FFAudioException">File when the file can not be opened.</exception>
    public static unsafe Lyrics? Read(string pathOrUrl)
    {
        int error;
        var p = Lib.au_lyrics_read(pathOrUrl, &error);
        if (p == null)
        {
            if ((ResultCode)error == ResultCode.NothingToDo) return null;
            throw new FFAudioException((ResultCode)error, pathOrUrl);
        }
        return Take(p);
    }

    /// <summary>LRC or plain lyrics text.</summary>
    public static unsafe Lyrics Parse(string text)
    {
        var bytes = Encoding.UTF8.GetBytes(text);
        int error;
        AuLyrics* p;
        fixed (byte* t = bytes) p = Lib.au_lyrics_parse(t, (nuint)bytes.Length, &error);
        if (p == null) throw new FFAudioException((ResultCode)error, "lyrics");
        return Take(p);
    }

    /// <summary>The index of the line sung at <paramref name="seconds"/> (the last one at or before it); -1 before the first and for plain lyrics.</summary>
    public int LineAt(double seconds)
    {
        if (!Synced || Lines.Count == 0 || seconds < Lines[0].Time) return -1;
        int lo = 0, hi = Lines.Count - 1;
        while (lo < hi)
        {
            var mid = lo + (hi - lo + 1) / 2;
            if (Lines[mid].Time <= seconds) lo = mid;
            else hi = mid - 1;
        }
        return lo;
    }

    private static unsafe Lyrics Take(AuLyrics* p)
    {
        try
        {
            var lines = new LyricsLine[p->count];
            for (var i = 0; i < p->count; i++) lines[i] = new LyricsLine(p->lines[i]->time, Str(p->lines[i]->text));
            return new Lyrics(B(p->synced), lines, Str(p->text), Str(p->language), (LyricsSource)p->source);
        }
        finally { Lib.au_lyrics_release(p); }
    }
}
