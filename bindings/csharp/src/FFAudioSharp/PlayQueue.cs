using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using FFAudioSharp.Interop;
using static FFAudioSharp.Interop.Util;

namespace FFAudioSharp;

/// <summary>Sort keys for <see cref="Playlist.Sort"/>.</summary>
public enum PlaylistSort
{
    /// <summary>The order the entries were first added (undoes a sort).</summary>
    Added = 0,
    /// <summary>The title, or the file name when there is none.</summary>
    Title = 1,
    Path = 2,
    /// <summary>Unknown durations first.</summary>
    Duration = 3,
    UserKey = 4,
}

/// <summary>What <see cref="PlayQueue"/> plays again.</summary>
public enum Repeat
{
    Off = 0,
    /// <summary>The playlist again from its start (a shuffled one in the same order).</summary>
    All = 1,
    /// <summary>The current entry again (<see cref="PlayQueue.Next"/> still moves on).</summary>
    One = 2,
}

/// <summary>
/// A list of entries in order, each with an id that names it from then on (copies keep it, so a copied entry can be found in
/// the list it came from). Only a list: it never opens files. Used by one thread at a time.
/// </summary>
public sealed unsafe class Playlist : IDisposable
{
    private nint _playlist;
    private readonly PlayQueue? _owner;   // the queue's own list: freed with the queue

    public Playlist()
    {
        _playlist = Lib.au_playlist_create();
        if (_playlist == 0) throw new FFAudioException(ResultCode.NoMemory);
    }

    private Playlist(nint handle, PlayQueue? owner)
    {
        _playlist = handle;
        _owner = owner;
    }

    internal static Playlist Owned(nint handle, PlayQueue owner) => new(handle, owner);

    ~Playlist() => Free();

    internal nint Handle => _owner != null ? _owner.Check(_playlist) : _playlist != 0 ? _playlist : throw new ObjectDisposedException(nameof(Playlist));

    /// <summary>A copy with the same ids.</summary>
    public Playlist Copy()
    {
        var p = Lib.au_playlist_copy(Handle);
        if (p == 0) throw new FFAudioException(ResultCode.NoMemory);
        return new Playlist(p, null);
    }

    public int Count => Lib.au_playlist_count(Handle);

    public PlaylistEntry this[int index] =>
        PlaylistEntry.From(Lib.au_playlist_at(Handle, index)) ?? throw new ArgumentOutOfRangeException(nameof(index));

    /// <summary>A copy of every entry, in order.</summary>
    public IReadOnlyList<PlaylistEntry> Entries
    {
        get
        {
            var n = Count;
            var list = new List<PlaylistEntry>(n);
            for (var i = 0; i < n; i++) list.Add(this[i]);
            return list;
        }
    }

    public PlaylistEntry? Find(long id) => PlaylistEntry.From(Lib.au_playlist_find(Handle, id));

    /// <summary>The entry's index, or -1.</summary>
    public int IndexOf(long id) => Math.Max(-1, Lib.au_playlist_index_of(Handle, id));

    /// <summary>A new entry before <paramref name="index"/> (-1 = at the end); its id.</summary>
    public long Add(string path, int index = -1, string? title = null, string? userKey = null)
    {
        var id = Lib.au_playlist_add(Handle, index, path);
        if (id < 0) throw new FFAudioException((ResultCode)id, path);
        if (title != null) SetTitle(id, title);
        if (userKey != null) SetUserKey(id, userKey);
        return id;
    }

    /// <summary>A copy of <paramref name="source"/>'s entry <paramref name="id"/>: the id it got (the same, unless this list has it already).</summary>
    public long AddFrom(Playlist source, long id, int index = -1)
    {
        var r = Lib.au_playlist_add_from(Handle, index, source.Handle, id);
        if (r < 0) throw new FFAudioException((ResultCode)r, "add from");
        return r;
    }

    public int AddList(Playlist source, int index = -1) => Check(Lib.au_playlist_add_list(Handle, index, source.Handle), "add list");

    /// <summary>The entries of an M3U/M3U8/PLS file or URL; how many were added.</summary>
    public int AddFile(string pathOrUrl, int index = -1)
    {
        int error;
        var p = Lib.au_playlist_read(pathOrUrl, &error);
        if (p == null) throw new FFAudioException((ResultCode)error, pathOrUrl);
        try { return Check(Lib.au_playlist_add_file(Handle, index, p), "add file"); }
        finally { Lib.au_playlist_file_release(p); }
    }

    /// <summary>The tracks of a cue sheet, embedded cue sheet or chapters (with ranges and ReplayGain values); how many.</summary>
    public int AddCue(string pathOrUrl, int index = -1)
    {
        int error;
        var p = Lib.au_cue_read(pathOrUrl, &error);
        if (p == null) throw new FFAudioException((ResultCode)error, pathOrUrl);
        try { return Check(Lib.au_playlist_add_cue(Handle, index, p), "add cue"); }
        finally { Lib.au_cue_release(p); }
    }

    public void Remove(long id) => Check(Lib.au_playlist_remove(Handle, id), "remove");
    public void Clear() => Check(Lib.au_playlist_clear(Handle), "clear");
    /// <summary>Moves an entry to <paramref name="index"/>, the place it has afterwards.</summary>
    public void Move(long id, int index) => Check(Lib.au_playlist_move(Handle, id, index), "move");

    /// <summary>Puts the entries in this order (every id once).</summary>
    public void SetOrder(ReadOnlySpan<long> ids)
    {
        fixed (long* p = ids) Check(Lib.au_playlist_set_order(Handle, p, ids.Length), "order");
    }

    public void SetTitle(long id, string? title) => Check(Lib.au_playlist_set_title(Handle, id, title), "title");
    public void SetDuration(long id, double seconds) => Check(Lib.au_playlist_set_duration(Handle, id, seconds), "duration");
    public void SetRange(long id, double startSeconds, double lengthSeconds) => Check(Lib.au_playlist_set_range(Handle, id, startSeconds, lengthSeconds), "range");
    public void SetUserKey(long id, string? key) => Check(Lib.au_playlist_set_user_key(Handle, id, key), "user key");

    public void SetReplayGain(long id, ReplayGain? replayGain)
    {
        if (replayGain is { } rg)
        {
            var n = rg.ToNative();
            Check(Lib.au_playlist_set_replaygain(Handle, id, &n), "replaygain");
        }
        else Check(Lib.au_playlist_set_replaygain(Handle, id, null), "replaygain");
    }

    /// <summary>Sorts (stable, so sorts combine). Text ignores ASCII case and compares numbers by value.</summary>
    public void Sort(PlaylistSort key = PlaylistSort.Title, bool descending = false) => Check(Lib.au_playlist_sort(Handle, (int)key, descending), "sort");

    /// <summary>Sorts by a key of your own (stable), e.g. data looked up by <see cref="PlaylistEntry.UserKey"/>.</summary>
    public void SortBy<TKey>(Func<PlaylistEntry, TKey> key, bool descending = false)
    {
        var entries = Entries;
        var sorted = descending ? entries.OrderByDescending(key) : entries.OrderBy(key);
        SetOrder(sorted.Select(e => e.Id).ToArray());
    }

    private void Free()
    {
        if (_owner != null) return;
        var p = Interlocked.Exchange(ref _playlist, 0);
        if (p != 0) Lib.au_playlist_free(p);
    }

    public void Dispose()
    {
        Free();
        GC.SuppressFinalize(this);
    }
}

/// <summary>
/// What plays: history &lt;- current -&gt; up next -&gt; the queue's playlist (a copy of a <see cref="Playlist"/>, in its order or
/// shuffled). The queue only keeps the order; the application plays its entries and says what started
/// (<see cref="SetCurrent"/> on <see cref="TrackStartedEvent"/>). Used by one thread at a time.
/// </summary>
public sealed unsafe class PlayQueue : IDisposable
{
    private nint _queue;

    public PlayQueue()
    {
        _queue = Lib.au_play_queue_create();
        if (_queue == 0) throw new FFAudioException(ResultCode.NoMemory);
        Playlist = Playlist.Owned(Lib.au_play_queue_playlist(_queue), this);
        UpNext = Playlist.Owned(Lib.au_play_queue_up_next(_queue), this);
    }

    ~PlayQueue() => Free();

    internal nint Check(nint ownedList) => _queue != 0 ? ownedList : throw new ObjectDisposedException(nameof(PlayQueue));
    private nint Handle => _queue != 0 ? _queue : throw new ObjectDisposedException(nameof(PlayQueue));

    /// <summary>The queue's own copy of the playlist it plays from.</summary>
    public Playlist Playlist { get; }
    /// <summary>Explicit picks, played before the rest of the playlist: index 0 plays next. Entries added get new ids.</summary>
    public Playlist UpNext { get; }

    /// <summary>Plays from a copy of <paramref name="playlist"/> (same ids); <paramref name="startId"/> becomes current (0: the current entry stays).</summary>
    public void SetPlaylist(Playlist playlist, long startId = 0) => Util.Check(Lib.au_play_queue_set_playlist(Handle, playlist.Handle, startId), "playlist");

    public bool Shuffled
    {
        get => Lib.au_play_queue_shuffled(Handle);
        set => Util.Check(Lib.au_play_queue_set_shuffle(Handle, value), "shuffle");
    }

    public void SetRepeat(Repeat mode) => Util.Check(Lib.au_play_queue_set_repeat(Handle, (int)mode), "repeat");
    /// <summary>Entries the history keeps (default 100, 0 = none).</summary>
    public void SetHistorySize(int entries) => Util.Check(Lib.au_play_queue_set_history_size(Handle, entries), "history size");
    /// <summary>A new playlist also empties up next and the history (default: they stay).</summary>
    public void SetClearOnNewPlaylist(bool clear) => Util.Check(Lib.au_play_queue_set_clear_on_new_playlist(Handle, clear), "clear on new playlist");
    public void SetShuffleSeed(ulong seed) => Util.Check(Lib.au_play_queue_set_shuffle_seed(Handle, seed), "seed");

    public PlaylistEntry? Current => PlaylistEntry.From(Lib.au_play_queue_current(Handle));
    /// <summary>What plays after the current entry; null when nothing does.</summary>
    public PlaylistEntry? PeekNext() => PlaylistEntry.From(Lib.au_play_queue_peek_next(Handle));
    /// <summary>This entry (of up next or the playlist) is playing now.</summary>
    public void SetCurrent(long id) => Util.Check(Lib.au_play_queue_set_current(Handle, id), "current");
    /// <summary>Skips to what comes next and returns it; null at the end.</summary>
    public PlaylistEntry? Next() => PlaylistEntry.From(Lib.au_play_queue_next(Handle));
    /// <summary>Goes back through the history and returns the new current entry; null when the history is empty.</summary>
    public PlaylistEntry? Previous() => PlaylistEntry.From(Lib.au_play_queue_previous(Handle));

    /// <summary>The playlist in play order (its own, or the shuffled one).</summary>
    public IReadOnlyList<PlaylistEntry> Order
    {
        get
        {
            var n = Lib.au_play_queue_order_count(Handle);
            var list = new List<PlaylistEntry>(n);
            for (var i = 0; i < n; i++) list.Add(PlaylistEntry.From(Lib.au_play_queue_order_at(Handle, i))!);
            return list;
        }
    }

    /// <summary>The position in <see cref="Order"/> of the playlist entry played last; -1 when none has.</summary>
    public int OrderPosition => Lib.au_play_queue_order_position(Handle);

    /// <summary>Moves an entry in what plays (up next within it, the playlist in the play order).</summary>
    public void Move(long id, int position) => Util.Check(Lib.au_play_queue_move(Handle, id, position), "move");
    /// <summary>The shuffled order becomes the playlist's own; shuffle goes off.</summary>
    public void KeepOrder() => Util.Check(Lib.au_play_queue_keep_order(Handle), "keep order");

    /// <summary>Plays the playlist in this order (every id once), shuffle on: a saved session, say.</summary>
    public void SetOrder(ReadOnlySpan<long> ids)
    {
        fixed (long* p = ids) Util.Check(Lib.au_play_queue_set_order(Handle, p, ids.Length), "order");
    }

    /// <summary>What played, most recent first.</summary>
    public IReadOnlyList<PlaylistEntry> History
    {
        get
        {
            var n = Lib.au_play_queue_history_count(Handle);
            var list = new List<PlaylistEntry>(n);
            for (var i = 0; i < n; i++) list.Add(PlaylistEntry.From(Lib.au_play_queue_history_at(Handle, i))!);
            return list;
        }
    }

    public void ClearHistory() => Util.Check(Lib.au_play_queue_clear_history(Handle), "clear history");

    private void Free()
    {
        var q = Interlocked.Exchange(ref _queue, 0);
        if (q != 0) Lib.au_play_queue_free(q);
    }

    public void Dispose()
    {
        Free();
        GC.SuppressFinalize(this);
    }
}
