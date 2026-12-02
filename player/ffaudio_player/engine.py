"""The player without its UI: the queue, playback through ffaudio, gapless and crossfaded transitions, repeat and
shuffle, settings and effects.

Threads: everything here runs on one thread (the UI's). A pump thread only waits for ffaudio's events and hands
each one to that thread with `post`; the probe and loudness workers do the same with what they find. So no state
here needs a lock.

The queue is ffaudio's play queue (ffaudio.PlayQueue): up next (the "play next" picks, played first and never
shuffled), then the queue itself, the order the user made (`truth`), played in that order or shuffled. Turning
shuffle off continues from the current track in the order the user made. `items` is what the queue pane shows: up
next, then the queue in play order. Every entry of the play queue has its own Item (`user_key` is the Item's uid),
which holds what the player knows about it (tags, errors).

How the queue meets ffaudio: ffaudio plays one track and holds at most one queued after it. When the current track
nears its end, ffaudio says PrepareNext and the engine queues what the play queue says comes next
(ffaudio.queue()), which then starts gaplessly or crossfaded; when it starts, the play queue is told. Every track
given to ffaudio has a handle; `handles` maps it back to its Item until the track has ended.
"""
from __future__ import annotations

import collections
import concurrent.futures
import dataclasses
import os
import threading
from typing import Callable, Optional

import ffaudio

from .effects import Effects
from .library import Item, new_uid
from .settings import Settings

FADE_CURVES = {"equal_power": ffaudio.FadeCurve.EQUAL_POWER, "linear": ffaudio.FadeCurve.LINEAR,
               "s_curve": ffaudio.FadeCurve.S_CURVE, "logarithmic": ffaudio.FadeCurve.LOGARITHMIC,
               "exponential": ffaudio.FadeCurve.EXPONENTIAL}
RG_MODES = {"off": ffaudio.ReplayGainMode.OFF, "track": ffaudio.ReplayGainMode.TRACK,
            "album": ffaudio.ReplayGainMode.ALBUM}
RG_REFERENCE_LUFS = -18.0   # ReplayGain 2.0: the gains in the tags are relative to this


class Engine:
    def __init__(self, settings: Settings, post: Callable[[Callable[[], None]], None]):
        self.s = settings
        self.post = post                        # runs a function on the engine's thread
        self.effects = Effects(settings.effects)
        self.q = ffaudio.PlayQueue()
        # Repeat one is ffaudio's loop (gapless); the play queue repeats the whole queue
        self.q.set_repeat(ffaudio.Repeat.ALL if settings.repeat == "all" else ffaudio.Repeat.OFF)
        self.by_key: dict[str, Item] = {}       # user_key -> Item, for every entry of the play queue
        self.items: list[Item] = []             # the queue pane: up next, then the queue in play order
        self.truth: list[Item] = []             # the queue in the order the user made
        self.current: Optional[Item] = None     # the one being heard
        self.handles: dict[int, Item] = {}      # every track ffaudio has and has not ended yet
        self.next_handle = 0                    # the track queued in ffaudio after the current one
        self.device: Optional[ffaudio.Device] = None
        self.buffering: Optional[ffaudio.Buffering] = None
        self.stream_title = ""                  # a stream's "now playing"
        self.log = collections.deque(maxlen=500)
        self._listeners: list[Callable[[str, object], None]] = []
        self._running = False
        self._pump: Optional[threading.Thread] = None
        self._probe = concurrent.futures.ThreadPoolExecutor(max_workers=2, thread_name_prefix="probe")
        self._probing: set[int] = set()
        self._resume: Optional[tuple[Item, float]] = None
        self._restore()

    def _restore(self) -> None:
        """The saved session: the queue, its shuffled order, up next and where it was."""
        s = self.s
        for d in s.queue:
            if isinstance(d, dict) and "path" in d:
                self._add_entry(self.q.playlist, Item.from_json(d), -1)
        ids = self.q.playlist.ids
        order = s.shuffle_order
        if s.shuffle and ids and sorted(order) == list(range(len(ids))):
            self.q.set_order([ids[i] for i in order])
        elif s.shuffle and ids:
            s.shuffle = False                   # no valid shuffled order saved: the order the user made
        for d in s.up_next:
            if isinstance(d, dict) and "path" in d:
                self._add_entry(self.q.up_next, Item.from_json(d), -1)
        play_order = self.q.order
        if 0 <= s.current < len(play_order):
            e = play_order[s.current]
            self.q.set_current(e.id)
            self._resume = (self.by_key[e.user_key], s.position)
        self._refresh()

    #+-----------------------------------------------------+
    #| The play queue and its Items                        |
    #+-----------------------------------------------------+

    def _add_entry(self, pl: ffaudio.Playlist, it: Item, index: int) -> int:
        id = pl.add(it.path, index, title=it.title or None, start_seconds=it.start, length_seconds=it.length,
                    replaygain=it.replaygain, user_key=str(it.uid))
        self.by_key[str(it.uid)] = it
        return id

    def _item(self, e: Optional[ffaudio.PlaylistEntry]) -> Optional[Item]:
        return self.by_key.get(e.user_key) if e else None

    def _entry_id(self, it: Item) -> tuple[Optional[ffaudio.Playlist], int]:
        """Where an Item's entry is (up next or the queue) and its id; (None, 0) when it is in neither."""
        key = str(it.uid)
        for pl in (self.q.up_next, self.q.playlist):
            for e in pl:
                if e.user_key == key:
                    return pl, e.id
        return None, 0

    def _refresh(self) -> None:
        """Brings `items` and `truth` up to date with the play queue, and drops Items that left it."""
        up = [self._item(e) for e in self.q.up_next]
        order = [self._item(e) for e in self.q.order]
        self.truth = [self._item(e) for e in self.q.playlist]
        self.items = [it for it in up + order if it is not None]
        live = {str(it.uid) for it in self.items}
        if self.current is not None:
            live.add(str(self.current.uid))
        live.update(str(it.uid) for it in self.handles.values())
        for e in self.q.history:
            live.add(e.user_key)
        self.by_key = {k: v for k, v in self.by_key.items() if k in live}

    def in_up_next(self, it: Item) -> bool:
        key = str(it.uid)
        return any(e.user_key == key for e in self.q.up_next)

    @property
    def up_next_count(self) -> int:
        return len(self.q.up_next)

    #+-----------------------------------------------------+
    #| Listeners (the UI)                                  |
    #+-----------------------------------------------------+

    def on(self, fn: Callable[[str, object], None]) -> None:
        """fn(kind, data) on the engine's thread. Kinds: queue, item (an Item changed), current, state, device,
        devices, log, error (a message), meta, scan."""
        self._listeners.append(fn)

    def _emit(self, kind: str, data: object = None) -> None:
        for fn in self._listeners:
            fn(kind, data)

    def _fail(self, what: str, e: Exception) -> None:
        self._emit("error", f"{what}: {e}")

    #+-----------------------------------------------------+
    #| Lifetime                                            |
    #+-----------------------------------------------------+

    def start(self) -> None:
        ffaudio.init("ffaudio player")
        ffaudio.set_gain_scan(ffaudio.GainScanSettings(on_cached=self._on_cached_thread))
        self.apply_all()
        ffaudio.open_device()   # at once, so the device and its format show before anything plays
        self._running = True
        self._pump = threading.Thread(target=self._pump_events, name="ffaudio events", daemon=True)
        self._pump.start()
        self.probe(self.items)

    def close(self) -> None:
        self.save_session()
        self._running = False
        try:
            ffaudio.gain_scan_cancel()
            ffaudio.shutdown()         # wakes the pump: wait_event() returns None from now on
        except ffaudio.Error:
            pass
        if self._pump:
            self._pump.join(timeout=2)
        self._probe.shutdown(wait=False, cancel_futures=True)
        try:
            ffaudio.gain_scan_stop()
        except ffaudio.Error:
            pass

    def save_session(self) -> None:
        entries = list(self.q.playlist)
        self.s.queue = [self.by_key[e.user_key].to_json() for e in entries]
        index = {e.id: i for i, e in enumerate(entries)}
        play_order = self.q.order
        self.s.shuffle_order = [index[e.id] for e in play_order] if self.q.shuffled else []
        self.s.up_next = [self.by_key[e.user_key].to_json() for e in self.q.up_next]
        cur = self.q.current
        pos = next((i for i, e in enumerate(play_order) if cur and e.id == cur.id), -1)
        self.s.current = pos if self.current is not None or self._resume else -1
        st = ffaudio.status() if self._running else None
        self.s.position = st.position if st and st.position > 0 and pos >= 0 else 0.0
        try:
            self.s.save()
        except OSError as e:
            self.log.append(f"could not save the settings: {e}")

    def _pump_events(self) -> None:
        while self._running:
            ev = ffaudio.wait_event(0.25)
            if ev is not None:
                self.post(lambda ev=ev: self._handle(ev))

    #+-----------------------------------------------------+
    #| Settings                                            |
    #+-----------------------------------------------------+

    def apply_all(self) -> None:
        s = self.s
        ffaudio.set_volume(min(max(s.volume, 0.0), 2.0))
        ffaudio.set_muted(s.muted)
        ffaudio.set_speed(s.speed, s.keep_pitch)
        ffaudio.set_loop_count(-1 if s.repeat == "one" else 0)
        ffaudio.set_prepare_next(max(1.0, s.prepare_next))
        try:
            ffaudio.set_device(s.device)
        except ffaudio.Error:
            ffaudio.set_device(None)
        self.apply_output()
        self.apply_replaygain()
        self.apply_crossfade()
        self.apply_effects()

    def apply_output(self) -> None:
        s = self.s
        try:
            ffaudio.set_output_format(s.channels, s.sample_rate)
        except ffaudio.Error as e:
            self._fail("output format", e)
        ffaudio.set_downmix(ffaudio.Downmix.NORMALIZED if s.downmix == "normalized" else ffaudio.Downmix.FULL_LEVEL)
        ffaudio.set_upmix(ffaudio.Upmix.SURROUND if s.upmix else ffaudio.Upmix.NONE)

    def apply_replaygain(self) -> None:
        s = self.s
        preamp = min(max(s.loudness_target - RG_REFERENCE_LUFS, -15.0), 15.0)
        try:
            ffaudio.set_replaygain(ffaudio.ReplayGainSettings(
                mode=RG_MODES.get(s.replaygain, ffaudio.ReplayGainMode.TRACK), preamp_db=preamp,
                fallback_gain_db=min(max(s.fallback_gain_db + preamp, -30.0), 15.0),
                prevent_clipping=s.prevent_clipping, measure_missing=s.measure_missing))
        except ffaudio.Error as e:
            self._fail("ReplayGain", e)

    def apply_crossfade(self) -> None:
        s = self.s
        curve = FADE_CURVES.get(s.crossfade_curve, ffaudio.FadeCurve.EQUAL_POWER)
        quick = ffaudio.Fade(s.skip_fade, ffaudio.FadeCurve.EQUAL_POWER)
        ffaudio.set_crossfade(ffaudio.Crossfade(on_track_end=ffaudio.Fade(s.crossfade, curve), on_skip=quick,
                                                on_play=quick, on_stop=quick,
                                                on_pause=ffaudio.Fade(s.pause_fade, ffaudio.FadeCurve.EQUAL_POWER)))

    @property
    def stereo_output(self) -> bool:
        return self.device is None or self.device.channels == 2

    def apply_effects(self) -> None:
        try:
            self.effects.apply(self.stereo_output)
        except ffaudio.Error as e:
            self._fail("effects", e)
        self._emit("state")

    def set_volume(self, v: float) -> None:
        self.s.volume = round(min(max(v, 0.0), 2.0), 2)
        ffaudio.set_volume(self.s.volume)
        if self.s.muted:
            self.toggle_mute()
        self._emit("state")

    def toggle_mute(self) -> None:
        self.s.muted = not self.s.muted
        ffaudio.set_muted(self.s.muted)
        self._emit("state")

    def set_speed(self, speed: float, keep_pitch: Optional[bool] = None) -> None:
        self.s.speed = round(min(max(speed, 0.25), 4.0), 2)
        if keep_pitch is not None:
            self.s.keep_pitch = keep_pitch
        ffaudio.set_speed(self.s.speed, self.s.keep_pitch)
        self._emit("state")

    def cycle_repeat(self) -> None:
        """Off, the queue (all), the track (one)."""
        self.set_repeat({"off": "all", "all": "one", "one": "off"}[self.s.repeat])

    def set_repeat(self, mode: str) -> None:
        self.s.repeat = mode
        ffaudio.set_loop_count(-1 if mode == "one" else 0)   # the track: ffaudio loops it, gaplessly
        self.q.set_repeat(ffaudio.Repeat.ALL if mode == "all" else ffaudio.Repeat.OFF)
        self._requeue()
        self._emit("state")

    def toggle_shuffle(self) -> None:
        """Shuffle the queue (the current track first), or play it in the order the user made again."""
        self.q.set_shuffle(not self.q.shuffled)
        self.s.shuffle = self.q.shuffled
        self._changed()
        self._emit("state")

    def _changed(self) -> None:
        """The play queue changed: show it, and queue what comes next now."""
        self._refresh()
        self._emit("queue")
        self._requeue()

    #+-----------------------------------------------------+
    #| Playback                                            |
    #+-----------------------------------------------------+

    def play_item(self, item: Item, at: float = 0.0) -> None:
        """Play it now (crossfading from what plays, per the play fade); what follows it is queued later."""
        item.error = ""   # asked for: try it again
        try:
            ffaudio.clear_queue()            # au_play() keeps a queued track: it would follow this one
            h = ffaudio.play(item.path, item.play_options())
        except ffaudio.Error as e:
            item.error = str(e)
            self._emit("item", item)
            self._fail(item.display_title, e)
            return
        self.handles[h] = item
        self.next_handle = 0
        self._resume = (item, at) if at > 0 else None
        # The queue goes on from it now: ffaudio's PrepareNext for it can come before its TrackStarted
        _, id = self._entry_id(item)
        if id:
            self.q.set_current(id)
            self._refresh()
            self._emit("queue")

    def play_pause(self) -> None:
        st = ffaudio.status()
        if st.handle:
            ffaudio.pause(not st.paused)
        elif self._resume:
            self.play_item(*self._resume)
        else:
            it = self._item(self.q.current) or self._item(self.q.peek_next())
            if it is None and self.items:
                it = self.items[0]
            if it:
                self.play_item(it)
        self._emit("state")

    def stop(self) -> None:
        ffaudio.stop()
        self._emit("state")

    def next(self) -> None:
        if self.next_handle:
            ffaudio.skip()                   # the queued track takes over, per the skip fade
            return
        it = self._item(self.q.next())
        if it:
            self._refresh()
            self._emit("queue")
            self.play_item(it)

    def previous(self) -> None:
        st = ffaudio.status()
        if st.handle and st.position > 3:
            ffaudio.seek(0)
            return
        it = self._item(self.q.previous())   # back through what played
        if it:
            self._refresh()
            self._emit("queue")
            self.play_item(it)
        elif st.handle:
            ffaudio.seek(0)

    def seek_by(self, seconds: float) -> None:
        st = ffaudio.status()
        if st.handle:
            target = max(0.0, st.position + seconds)
            if 0 < st.duration <= target:
                self.next()
            else:
                ffaudio.seek(target)

    def seek_fraction(self, fraction: float) -> None:
        if ffaudio.status().handle:
            ffaudio.seek_fraction(min(max(fraction, 0.0), 1.0))

    def _next_playable(self) -> Optional[Item]:
        """What comes next; entries that failed already are passed (ffaudio would ask again after the same track)."""
        for _ in range(len(self.items) + 1):
            e = self.q.peek_next()
            it = self._item(e)
            if it is None or not it.error:
                return it
            self.q.set_current(e.id)         # past it, as if it had played
            self._refresh()
        return None

    def _queue_next(self) -> None:
        while True:
            nxt = self._next_playable()
            if nxt is None:
                return
            try:
                h = ffaudio.queue(nxt.path, nxt.play_options())
            except ffaudio.Error as e:
                nxt.error = str(e)
                self._emit("item", nxt)
                continue
            self.handles[h] = nxt
            self.next_handle = h
            return

    def _requeue(self) -> None:
        """The queue or the order changed: what ffaudio holds as next may no longer be it."""
        if not self.next_handle:
            return
        want = self._item(self.q.peek_next())
        if want is self.handles.get(self.next_handle):
            return
        if want is None:
            ffaudio.clear_queue()
            self.next_handle = 0
        else:
            self._queue_next()               # replaces the queued track

    #+-----------------------------------------------------+
    #| Events                                              |
    #+-----------------------------------------------------+

    def _handle(self, ev: ffaudio.Event) -> None:
        if isinstance(ev, ffaudio.Log):
            if ev.level >= ffaudio.LogLevel.WARNING:
                self.log.append(f"[{ev.level.name.lower()}] {ev.message}")
                self._emit("log", ev)
        elif isinstance(ev, ffaudio.Device):
            self.device = ev
            if not ev.ok:
                self._emit("error", f"no output device could be opened ({ev.name or 'system default'})")
            self.apply_effects()   # stereo-only effects follow the channel count
            self._emit("device", ev)
        elif isinstance(ev, ffaudio.DevicesChanged):
            self._emit("devices")
        elif isinstance(ev, ffaudio.TrackOpened):
            item = self.handles.get(ev.handle)
            if item:
                if ev.duration > 0:
                    item.duration = ev.duration if not item.is_range else item.duration
                if item.info is None:
                    item.info = ffaudio.track_info(ev.handle)
                self._emit("item", item)
        elif isinstance(ev, ffaudio.TrackStarted):
            item = self.handles.get(ev.handle)
            if ev.handle == self.next_handle:
                self.next_handle = 0
            if item:
                self.current, item.error, self.stream_title, self.buffering = item, "", "", None
                _, id = self._entry_id(item)
                if id:
                    self.q.set_current(id)   # an up next pick leaves up next; the queue goes on from here
                    self._refresh()
                    self._emit("queue")
                if self._resume and self._resume[0] is item:
                    ffaudio.seek(self._resume[1])
                self._resume = None
                self._emit("current", item)
        elif isinstance(ev, ffaudio.TrackEnded):
            item = self.handles.pop(ev.handle, None)
            if ev.handle == self.next_handle:
                self.next_handle = 0
            if item and ev.reason == ffaudio.End.ERROR:
                item.error = ev.message or ffaudio.result_string(ev.error)
                self._emit("item", item)
                self._emit("error", f"{item.display_title}: {item.error}")
            if not self.handles:
                self.current = None if ev.reason != ffaudio.End.ERROR or item is self.current else self.current
                self._emit("current", None)
            self._emit("state")
        elif isinstance(ev, ffaudio.PrepareNext):
            self._queue_next()
        elif isinstance(ev, ffaudio.Buffering):
            self.buffering = ev if ev.active else None
            self._emit("state")
        elif isinstance(ev, ffaudio.StreamMetadata):
            self.stream_title = " - ".join(x for x in (ev.artist, ev.title) if x)
            self._emit("meta", self.stream_title)
        elif isinstance(ev, ffaudio.Restarted) or isinstance(ev, ffaudio.DurationChanged):
            self._emit("state")

    #+-----------------------------------------------------+
    #| The queue                                           |
    #+-----------------------------------------------------+

    def add(self, items: list[Item], play: bool = False) -> None:
        """At the end of the queue; while shuffled, at random places among the tracks still to come."""
        if not items:
            return
        for it in items:
            self._add_entry(self.q.playlist, it, -1)
        self.probe(items)
        self._changed()
        if play:
            self.play_item(items[0])

    def add_next(self, items: list[Item]) -> None:
        """Into up next, in front: they play right after the current track, before the rest of the queue."""
        if not items:
            return
        for i, it in enumerate(items):
            self._add_entry(self.q.up_next, it, i)
        self.probe(items)
        self._changed()

    def play_next(self, item: Item) -> None:
        """A row of the queue to play next: a pick of up next moves to its front; a track of the queue gets a copy
        in up next (it stays in the queue too)."""
        pl, id = self._entry_id(item)
        if pl is None:
            return
        if self.in_up_next(item):
            self.q.up_next.move(id, 0)
            self._changed()
        else:
            self.add_next([dataclasses.replace(item, uid=new_uid(), error="")])

    def remove(self, items: list[Item]) -> None:
        for it in items:
            pl, id = self._entry_id(it)
            if pl is not None:
                pl.remove(id)
        self._changed()

    def move(self, item: Item, delta: int) -> int:
        """Moves it in the queue as shown: within up next, or in the play order (while shuffled only there)."""
        pl, id = self._entry_id(item)
        if pl is not None:
            section = list(self.q.up_next) if pl is self.q.up_next else self.q.order
            i = next(k for k, e in enumerate(section) if e.id == id)
            j = max(0, min(i + delta, len(section) - 1))
            if i != j:
                self.q.move(id, j)
                self._changed()
        return self.items.index(item) if item in self.items else 0

    def clear(self) -> None:
        self.q.playlist.clear()
        self.q.up_next.clear()
        self._changed()

    def sort(self, key: str) -> None:
        """Sorts the queue (the order the user made); a sorted queue is not a shuffled one, so shuffle goes off."""
        keys = {"title": lambda it: it.display_title.lower(), "artist": lambda it: (it.display_artist.lower(),
                it.display_album.lower(), it.info.disc_number if it.info else 0,
                it.info.track_number if it.info else it.number), "album": lambda it: (it.display_album.lower(),
                it.info.disc_number if it.info else 0, it.info.track_number if it.info else it.number),
                "path": lambda it: (it.path, it.start)}
        k = keys[key]
        self.q.playlist.sort_by(lambda e: k(self.by_key[e.user_key]))
        self.q.set_shuffle(False)
        self.s.shuffle = False
        self._changed()
        self._emit("state")

    def find(self, paths: set, folder: Optional[str] = None) -> list[Item]:
        """The items of the queue as shown that play one of these files, or a file under this folder."""
        prefix = os.path.join(os.path.abspath(folder), "") if folder else None
        paths = {p if ffaudio.is_network_url(p) else os.path.abspath(p) for p in paths}
        found = []
        for it in self.items:
            p = it.path if it.is_url else os.path.abspath(it.path)
            if p in paths or (prefix and p.startswith(prefix)):
                found.append(it)
        return found

    def total_duration(self) -> float:
        return sum(max(0.0, it.display_duration) for it in self.items)

    #+-----------------------------------------------------+
    #| Background work                                     |
    #+-----------------------------------------------------+

    def probe(self, items: list[Item]) -> None:
        """Read tags and durations in the background, a few files at a time."""
        for it in items:
            if it.info is None and not it.is_url and it.uid not in self._probing:
                self._probing.add(it.uid)
                self._probe.submit(self._probe_one, it)

    def _probe_one(self, item: Item) -> None:
        try:
            info = ffaudio.probe(item.path)
        except ffaudio.Error as e:
            err = str(e)
            self.post(lambda: self._probed(item, None, err))
            return
        self.post(lambda: self._probed(item, info, ""))

    def _probed(self, item: Item, info: Optional[ffaudio.MediaInfo], error: str) -> None:
        self._probing.discard(item.uid)
        if info is not None:
            item.info = info
        elif error:
            item.error = error
        self._emit("item", item)

    def measure_loudness(self, items: Optional[list[Item]] = None) -> int:
        """Queue the local files for the ReplayGain cache: by folder, each measured as an album. Returns how many."""
        items = [it for it in (items or self.items) if not it.is_url]
        albums: dict[str, list[str]] = {}
        for it in items:
            paths = albums.setdefault(os.path.dirname(it.path), [])
            if it.path not in paths:
                paths.append(it.path)
        n = 0
        for paths in albums.values():
            try:
                n += ffaudio.gain_scan_request_album(paths) if len(paths) > 1 else ffaudio.gain_scan_request(paths)
            except ffaudio.Error as e:
                self._fail("loudness", e)
        self._emit("scan", ffaudio.gain_scan_pending())
        return n

    def _on_cached_thread(self, path: str, result: int, rg: Optional[ffaudio.ReplayGain]) -> None:
        # A scan worker thread: hand it over
        self.post(lambda: self._on_cached(path, result, rg))

    def _on_cached(self, path: str, result: int, rg) -> None:
        if result not in (0, ffaudio.Result.ERR_NOT_SAVED):
            self.log.append(f"loudness of {path}: {ffaudio.result_string(result)}")
        for it in self.items:
            if it.path == path:
                self._emit("item", it)
        self._emit("scan", ffaudio.gain_scan_pending())
