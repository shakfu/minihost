"""MIDI file rendering utilities for minihost.

This module provides functions to render MIDI files through audio plugins,
returning :class:`AudioBuffer` by default and ``numpy.ndarray`` on request
via the ``as_=`` keyword. Streaming and file-output variants are also
provided.
"""

from __future__ import annotations

import bisect
from typing import (
    TYPE_CHECKING,
    Any,
    Callable,
    Iterator,
    Optional,
    Protocol,
    Union,
    runtime_checkable,
)

if TYPE_CHECKING:
    import numpy as np

from minihost._core import AudioBuffer, Plugin, PluginChain, MidiFile
from minihost._core import _message_thread_poll

# Type alias for plugin or chain
PluginOrChain = Union[Plugin, PluginChain]


@runtime_checkable
class SupportsTransport(Protocol):
    """Anything the renderer can push a playhead into.

    ``Plugin`` satisfies this; ``PluginChain`` does not, since there is no
    chain-level transport to propagate. Keeping the capability in the type
    system means the renderer's ``hasattr`` guard and its call site cannot
    drift apart -- adding ``set_transport`` to ``PluginChain`` later is then
    the only change needed to drive tempo-synced plugins inside a chain.
    """

    def set_transport(
        self,
        bpm: float,
        time_sig_num: int = 4,
        time_sig_denom: int = 4,
        position_samples: int = 0,
        position_beats: float = 0.0,
        is_playing: bool = True,
        is_recording: bool = False,
        is_looping: bool = False,
        loop_start: int = 0,
        loop_end: int = 0,
    ) -> None: ...


def _coerce_block(block: AudioBuffer, as_: type | None) -> Any:
    """Convert a renderer block to the requested container type.

    ``None`` is treated the same as ``AudioBuffer`` (the default). For
    ``numpy.ndarray`` the fast path is ``AudioBuffer.as_ndarray()`` which
    returns a zero-copy view; that call lazy-imports numpy and raises
    a clear ImportError if numpy is not installed.
    """
    if as_ is None or as_ is AudioBuffer:
        return block
    return block.as_ndarray()


def _build_tempo_map(midi_file: MidiFile) -> list[tuple[int, float]]:
    """Build a tempo map from MIDI file events.

    Returns list of (tick, microseconds_per_quarter) sorted by tick.
    """
    tempo_map = []

    for track_idx in range(midi_file.num_tracks):
        events = midi_file.get_events(track_idx)
        for event in events:
            if event.get("type") == "tempo":
                bpm = event["bpm"]
                # A tempo meta of 0 us reads as bpm inf: every event after it
                # would land at one instant. Skipped, keeping the prior tempo.
                if not (0.0 < bpm < float("inf")):
                    continue
                us_per_quarter = 60_000_000.0 / bpm
                tempo_map.append((event["tick"], us_per_quarter))

    # Sort by tick, default tempo if none specified
    if not tempo_map:
        tempo_map.append((0, 500_000.0))  # 120 BPM default

    tempo_map.sort(key=lambda x: x[0])

    # Ensure we have a tempo at tick 0
    if tempo_map[0][0] != 0:
        tempo_map.insert(0, (0, 500_000.0))

    return tempo_map


def _tick_converter(
    tempo_map: list[tuple[int, float]], tpq: int
) -> Callable[[int], float]:
    """Return a tick -> seconds function for ``tempo_map``.

    Seconds at each tempo change are summed once, so each conversion is a
    binary search: O(log m) rather than O(m) for m tempo changes.
    """
    if tempo_map[0][0] != 0:
        tempo_map = [(0, tempo_map[0][1]), *tempo_map]
    ticks = [t for t, _ in tempo_map]
    tempos = [us / 1_000_000.0 for _, us in tempo_map]
    starts = [0.0]
    prev_tick, prev_tempo = 0, tempos[0]
    for t, tempo in zip(ticks[1:], tempos[1:]):
        starts.append(starts[-1] + ((t - prev_tick) / tpq) * prev_tempo)
        prev_tick, prev_tempo = t, tempo

    def convert(tick: int) -> float:
        i = max(bisect.bisect_right(ticks, tick) - 1, 0)
        return starts[i] + ((tick - ticks[i]) / tpq) * tempos[i]

    return convert


def _tick_to_seconds(tick: int, tempo_map: list[tuple[int, float]], tpq: int) -> float:
    """Convert one MIDI tick to seconds. Use :func:`_tick_converter` in loops."""
    return _tick_converter(tempo_map, tpq)(tick)


def _seconds_to_beats_and_bpm(
    seconds: float, tempo_map: list[tuple[int, float]], tpq: int
) -> tuple[float, float]:
    """Position in quarter notes, and the tempo in effect, at ``seconds``.

    The inverse of :func:`_tick_to_seconds`, walking the same tempo map. Needed
    to give a plugin a host playhead: ``position_beats`` must be musical time,
    not wall-clock time scaled by a single tempo, or anything tempo-synced
    drifts as soon as the piece changes tempo.
    """
    if not tempo_map or tpq <= 0:
        return 0.0, 120.0

    elapsed = 0.0
    beats = 0.0
    us_per_quarter = tempo_map[0][1]

    for i in range(len(tempo_map)):
        tick, us_per_quarter = tempo_map[i]
        if i + 1 < len(tempo_map):
            span_ticks = tempo_map[i + 1][0] - tick
            span_seconds = (span_ticks / tpq) * (us_per_quarter / 1_000_000.0)
            if elapsed + span_seconds > seconds:
                break
            elapsed += span_seconds
            beats += span_ticks / tpq
        else:
            break

    # Remainder inside the segment that is still running at `seconds`.
    remainder = max(0.0, seconds - elapsed)
    beats += remainder / (us_per_quarter / 1_000_000.0)
    return beats, 60_000_000.0 / us_per_quarter


def _seconds_to_samples(seconds: float, sample_rate: float) -> int:
    """Convert seconds to sample position."""
    return int(seconds * sample_rate)


def _collect_midi_events(midi_file: MidiFile) -> list[dict]:
    """Collect all MIDI events from all tracks, sorted by tick."""
    all_events = []

    for track_idx in range(midi_file.num_tracks):
        events = midi_file.get_events(track_idx)
        for event in events:
            # Only include playable events (not meta events like tempo)
            event_type = event.get("type")
            if event_type in (
                "note_on",
                "note_off",
                "control_change",
                "program_change",
                "pitch_bend",
                "sysex",
            ):
                all_events.append(event)

    # Sort by tick
    all_events.sort(key=lambda x: x["tick"])
    return all_events


def _event_to_midi_tuple(
    event: dict, sample_offset: int
) -> tuple[int, int, int, int] | tuple[int, bytes] | None:
    """Convert event dict to (sample_offset, status, data1, data2) tuple,
    or (sample_offset, bytes) for SysEx."""
    event_type = event["type"]
    if event_type == "sysex":
        return (sample_offset, event["data"])
    channel = event.get("channel", 0)

    if event_type == "note_on":
        status = 0x90 | channel
        data1 = event["pitch"]
        data2 = event["velocity"]
    elif event_type == "note_off":
        status = 0x80 | channel
        data1 = event["pitch"]
        data2 = event.get("velocity", 0)
    elif event_type == "control_change":
        status = 0xB0 | channel
        data1 = event["controller"]
        data2 = event["value"]
    elif event_type == "program_change":
        status = 0xC0 | channel
        data1 = event["program"]
        data2 = 0
    elif event_type == "pitch_bend":
        status = 0xE0 | channel
        value = event["value"]
        data1 = value & 0x7F
        data2 = (value >> 7) & 0x7F
    else:
        return None

    return (sample_offset, status, data1, data2)


def midi_file_to_events(
    midi_file: Union[MidiFile, str],
    sample_rate: float,
) -> list[tuple[int, int, int, int] | tuple[int, bytes]]:
    """Flatten a MIDI file to absolute sample-offset events.

    Returns a list of ``(sample_offset, status, data1, data2)`` tuples,
    and ``(sample_offset, bytes)`` for SysEx, sorted by sample offset,
    using the file's tempo map to convert ticks to samples at
    ``sample_rate``. Meta events (tempo, etc.) are dropped. This is the same
    conversion :class:`MidiRenderer` performs internally, exposed for
    callers (e.g. the project loader) that drive a graph block by block.

    Raises:
        RuntimeError: ``midi_file`` is a path that cannot be loaded.
    """
    if isinstance(midi_file, str):
        mf = MidiFile()
        if not mf.load(midi_file):
            raise RuntimeError(f"Failed to load MIDI file: {midi_file}")
    else:
        mf = midi_file

    tempo_map = _build_tempo_map(mf)
    tpq = mf.ticks_per_quarter
    events: list[tuple[int, int, int, int] | tuple[int, bytes]] = []
    to_seconds = _tick_converter(tempo_map, tpq)
    for event in _collect_midi_events(mf):
        seconds = to_seconds(event["tick"])
        offset = _seconds_to_samples(seconds, sample_rate)
        tup = _event_to_midi_tuple(event, offset)
        if tup is not None:
            events.append(tup)
    events.sort(key=lambda e: e[0])
    return events


def _is_auto_tail(tail_seconds: object) -> bool:
    """Check if tail_seconds requests auto-detection."""
    return tail_seconds == "auto"


# Default threshold for auto-tail detection: -80 dB in linear amplitude
_AUTO_TAIL_THRESHOLD = 1e-4
# Number of consecutive silent blocks before stopping
_AUTO_TAIL_SILENT_BLOCKS = 4
# Maximum auto-tail duration in seconds (safety cap)
_AUTO_TAIL_MAX_SECONDS = 30.0


def render_midi_stream(
    plugin: PluginOrChain,
    midi_file: Union[MidiFile, str],
    block_size: int = 512,
    tail_seconds: Optional[Union[float, str]] = None,
    tail_threshold: float = _AUTO_TAIL_THRESHOLD,
    max_tail_seconds: float = _AUTO_TAIL_MAX_SECONDS,
    as_: type | None = None,
) -> "Iterator[AudioBuffer | np.ndarray]":
    """Render MIDI file through plugin or chain as a generator of audio blocks.

    Args:
        plugin: Plugin or PluginChain instance to render through
        midi_file: MidiFile object or path to MIDI file
        block_size: Audio block size in samples
        tail_seconds: Extra time to render after MIDI ends for reverb/delay tails.
                     None = use plugin/chain tail_seconds, 0 = no tail,
                     "auto" = detect tail by monitoring output level
        tail_threshold: Peak amplitude threshold for auto-tail detection (linear).
                       Default is 1e-4 (~-80 dB). Only used when tail_seconds="auto".
        max_tail_seconds: Maximum tail duration for auto mode (safety cap).
                         Default is 30.0 seconds.
        as_: Container type for each yielded block. ``AudioBuffer``
            (default) or ``numpy.ndarray``.

    Yields:
        Audio blocks of shape ``(channels, n)`` where ``n <= block_size``.
        Type matches the ``as_`` argument.

    Example:
        >>> plugin = minihost.Plugin("synth.vst3", sample_rate=48000)
        >>> for block in minihost.render_midi_stream(plugin, "song.mid"):
        ...     # Process or write each block
        ...     pass

        >>> # numpy blocks if you prefer
        >>> import numpy as np
        >>> for block in minihost.render_midi_stream(plugin, "song.mid",
        ...                                          as_=np.ndarray):
        ...     ...
    """
    renderer = MidiRenderer(
        plugin,
        midi_file,
        block_size=block_size,
        tail_seconds=tail_seconds,
        tail_threshold=tail_threshold,
        max_tail_seconds=max_tail_seconds,
    )
    while not renderer.is_finished:
        block = renderer.render_block()
        if block is not None:
            yield _coerce_block(block, as_)


def render_midi(
    plugin: PluginOrChain,
    midi_file: Union[MidiFile, str],
    block_size: int = 512,
    tail_seconds: Optional[Union[float, str]] = None,
    dtype: Optional[type] = None,
    tail_threshold: float = _AUTO_TAIL_THRESHOLD,
    max_tail_seconds: float = _AUTO_TAIL_MAX_SECONDS,
    as_: type | None = None,
) -> "AudioBuffer | np.ndarray":
    """Render MIDI file through plugin or chain to a single buffer.

    Args:
        plugin: Plugin or PluginChain instance to render through
        midi_file: MidiFile object or path to MIDI file
        block_size: Audio block size in samples
        tail_seconds: Extra time to render after MIDI ends for reverb/delay tails.
                     "auto" = detect tail by monitoring output level.
        dtype: When ``as_=numpy.ndarray``, the dtype of the returned array
            (``np.float32`` or ``np.float64``). Ignored for the
            ``AudioBuffer`` path (always float32). Requires numpy installed.
        tail_threshold: Peak amplitude threshold for auto-tail detection (linear).
        max_tail_seconds: Maximum tail duration for auto mode (safety cap).
        as_: Container type for the returned audio. ``AudioBuffer``
            (default, no numpy required) or ``numpy.ndarray`` (requires
            numpy installed).

    Returns:
        An ``AudioBuffer`` or ``numpy.ndarray`` of shape
        ``(channels, total_samples)``. Type matches the ``as_`` argument.

    Example:
        >>> plugin = minihost.Plugin("synth.vst3", sample_rate=48000)
        >>> audio = minihost.render_midi(plugin, "song.mid")
        >>> print(f"Rendered {audio.frames / 48000:.2f} seconds")
    """
    renderer = MidiRenderer(
        plugin,
        midi_file,
        block_size=block_size,
        tail_seconds=tail_seconds,
        tail_threshold=tail_threshold,
        max_tail_seconds=max_tail_seconds,
    )
    return renderer.render_all(dtype=dtype, as_=as_)


def render_midi_to_file(
    plugin: PluginOrChain,
    midi_file: Union[MidiFile, str],
    output_path: str,
    block_size: int = 512,
    tail_seconds: Optional[Union[float, str]] = None,
    bit_depth: int = 24,
    tail_threshold: float = _AUTO_TAIL_THRESHOLD,
    max_tail_seconds: float = _AUTO_TAIL_MAX_SECONDS,
    normalize: Optional[float] = None,
    progress_callback: Optional[Callable[[int, int], None]] = None,
) -> int:
    """Render MIDI file through plugin or chain and write to audio file.

    Args:
        plugin: Plugin or PluginChain instance to render through
        midi_file: MidiFile object or path to MIDI file
        output_path: Output WAV file path
        block_size: Audio block size in samples
        tail_seconds: Extra time to render after MIDI ends.
                     "auto" = detect tail by monitoring output level.
        bit_depth: Output bit depth (16, 24, or 32 for float)
        tail_threshold: Peak amplitude threshold for auto-tail detection (linear).
        max_tail_seconds: Maximum tail duration for auto mode (safety cap).
        normalize: If not None, peak-normalize the rendered audio to this
            target in dBFS (0.0 = full scale).
        progress_callback: Optional callable ``(rendered_frames,
            total_frames)`` invoked once per block.

    Returns:
        Number of samples written

    Example:
        >>> plugin = minihost.Plugin("synth.vst3", sample_rate=48000)
        >>> samples = minihost.render_midi_to_file(plugin, "song.mid", "output.wav")
        >>> print(f"Wrote {samples} samples")
    """
    from minihost.audio_io import write_audio

    if bit_depth not in (16, 24, 32):
        raise ValueError("bit_depth must be 16, 24, or 32")

    # Use MidiRenderer directly so we can pre-allocate the output AudioBuffer
    # against its known total_samples upper bound. AudioBuffer slice
    # assignment (which accepts AudioBuffer sources via DLPack) replaces the
    # previous numpy-view approach and removes numpy from this code path.
    renderer = MidiRenderer(
        plugin,
        midi_file,
        block_size=block_size,
        tail_seconds=tail_seconds,
        tail_threshold=tail_threshold,
        max_tail_seconds=max_tail_seconds,
    )
    sample_rate = int(plugin.sample_rate)
    out_channels = renderer.channels
    total = renderer.total_samples

    if total == 0:
        write_audio(
            output_path, AudioBuffer(out_channels, 0), sample_rate, bit_depth=bit_depth
        )
        return 0

    audio = AudioBuffer(out_channels, total)
    written = 0
    while not renderer.is_finished:
        block = renderer.render_block()
        if block is None:
            continue
        n = block.frames
        # Defensive: never write past the pre-allocated extent.
        if written + n > total:
            n = total - written
            if n <= 0:
                break
            block = block[:, :n]
        audio[:, written : written + n] = block
        written += n
        if progress_callback is not None:
            progress_callback(min(written, total), total)

    if written < total:
        audio = audio[:, :written]  # trim

    if progress_callback is not None:
        progress_callback(audio.frames, audio.frames)

    if normalize is not None:
        from minihost.process import _normalize_peak

        _normalize_peak(audio, float(normalize))

    write_audio(output_path, audio, sample_rate, bit_depth=bit_depth)
    return written


class MidiRenderer:
    """Stateful MIDI renderer for advanced use cases.

    Provides fine-grained control over the rendering process,
    useful for real-time visualization, progress tracking, or
    custom output handling.

    Example:
        >>> renderer = minihost.MidiRenderer(plugin, "song.mid")
        >>> print(f"Duration: {renderer.duration_seconds:.2f}s")
        >>>
        >>> while not renderer.is_finished:
        ...     block = renderer.render_block()
        ...     progress = renderer.progress
        ...     print(f"Progress: {progress:.1%}")
    """

    def __init__(
        self,
        plugin: PluginOrChain,
        midi_file: Union[MidiFile, str],
        block_size: int = 512,
        tail_seconds: Optional[Union[float, str]] = None,
        tail_threshold: float = _AUTO_TAIL_THRESHOLD,
        max_tail_seconds: float = _AUTO_TAIL_MAX_SECONDS,
    ):
        """Initialize renderer.

        Args:
            plugin: Plugin or PluginChain instance to render through
            midi_file: MidiFile object or path to MIDI file
            block_size: Audio block size in samples
            tail_seconds: Extra time after MIDI ends for tails.
                         "auto" = detect tail by monitoring output level.
            tail_threshold: Peak amplitude threshold for auto-tail detection.
            max_tail_seconds: Maximum tail duration for auto mode.
        """
        self.plugin = plugin
        self.block_size = block_size
        self._auto_tail = _is_auto_tail(tail_seconds)
        self._tail_threshold = tail_threshold
        self._consecutive_silent = 0

        # Load MIDI file if path provided
        if isinstance(midi_file, str):
            self._midi_file = MidiFile()
            if not self._midi_file.load(midi_file):
                raise RuntimeError(f"Failed to load MIDI file: {midi_file}")
        else:
            self._midi_file = midi_file

        # Get parameters
        self.sample_rate = plugin.sample_rate
        self._tpq = self._midi_file.ticks_per_quarter
        # Input is silence for a MIDI-driven render, so provisioning a
        # generous stereo-minimum input buffer is harmless. Output, however,
        # should match the plugin's real channel count: a genuine mono plugin
        # renders one channel (floored at 1 so a 0-output plugin still gets a
        # valid buffer), rather than a stereo file with a silent second
        # channel.
        self._in_channels = max(plugin.num_input_channels, 2)
        self._out_channels = max(plugin.num_output_channels, 1)

        # Determine tail length
        if self._auto_tail:
            effective_tail = max_tail_seconds
        elif tail_seconds is None:
            effective_tail = plugin.tail_seconds
            if effective_tail <= 0 or effective_tail > 30:
                effective_tail = 2.0
        else:
            from minihost.process import _check_tail_seconds

            effective_tail = _check_tail_seconds(tail_seconds)
        self._tail_seconds = effective_tail

        # Build tempo map and collect events
        self._tempo_map = _build_tempo_map(self._midi_file)
        all_events = _collect_midi_events(self._midi_file)

        # Find total duration
        if all_events:
            last_tick = max(e["tick"] for e in all_events)
            self._midi_duration = _tick_to_seconds(
                last_tick, self._tempo_map, self._tpq
            )
        else:
            self._midi_duration = 0.0

        self._midi_end_samples = _seconds_to_samples(
            self._midi_duration, self.sample_rate
        )
        self._total_duration = self._midi_duration + self._tail_seconds
        self._total_samples = _seconds_to_samples(
            self._total_duration, self.sample_rate
        )

        # Latency compensation: a plugin reporting N samples of latency emits
        # the response to a MIDI event at input sample T at output sample T+N.
        # To time-align the rendered audio with MIDI tempo positions, we
        # render N extra input samples past the user-visible end and skip
        # the first N output samples (which contain pre-roll silence and
        # nothing else, since no MIDI event has registered yet).
        #
        # The user-facing properties (duration_seconds, total_samples,
        # progress) continue to report the user-visible duration. Internal
        # bookkeeping uses _render_samples for the loop bound.
        try:
            _message_thread_poll()  # see process._prepare_render
            self._latency = int(plugin.latency_samples)
        except Exception:
            self._latency = 0
        if self._latency < 0:
            self._latency = 0
        self._render_samples = self._total_samples + self._latency
        self._skip_remaining = self._latency

        # Convert events to sample positions
        self._events_with_samples = []
        to_seconds = _tick_converter(self._tempo_map, self._tpq)
        for event in all_events:
            seconds = to_seconds(event["tick"])
            sample_pos = _seconds_to_samples(seconds, self.sample_rate)
            self._events_with_samples.append((sample_pos, event))

        # Create buffers
        # Persistent block-sized scratch buffers. AudioBuffers are
        # zero-initialized on construction; clear() is invoked per-block
        # inside render_block(). Plugin.process_midi accepts AudioBuffer
        # via DLPack so no numpy is involved on the hot path.
        self._input_buffer = AudioBuffer(self._in_channels, block_size)
        self._output_buffer = AudioBuffer(self._out_channels, block_size)

        # PluginChain has no chain-level set_transport, so tempo-synced
        # plugins inside a chain still cannot be driven from here. Narrow
        # once at construction rather than re-testing per block; None means
        # "no transport to push".
        self._transport: SupportsTransport | None = (
            plugin if isinstance(plugin, SupportsTransport) else None
        )

        # State
        self._current_sample = 0
        self._event_idx = 0
        self._auto_tail_finished = False

    @property
    def duration_seconds(self) -> float:
        """Total duration including tail, in seconds."""
        return self._total_duration

    @property
    def midi_duration_seconds(self) -> float:
        """Duration of MIDI content (excluding tail), in seconds."""
        return self._midi_duration

    @property
    def total_samples(self) -> int:
        """Total number of samples to render."""
        return self._total_samples

    @property
    def current_sample(self) -> int:
        """Current sample position."""
        return self._current_sample

    @property
    def current_time(self) -> float:
        """Current time in seconds."""
        return self._current_sample / self.sample_rate

    @property
    def progress(self) -> float:
        """Rendering progress as fraction (0.0 to 1.0)."""
        if self._render_samples == 0:
            return 1.0
        return min(1.0, self._current_sample / self._render_samples)

    @property
    def is_finished(self) -> bool:
        """True if rendering is complete."""
        if self._auto_tail_finished:
            return True
        return self._current_sample >= self._render_samples

    @property
    def channels(self) -> int:
        """Number of output channels."""
        return self._out_channels

    @property
    def latency_samples(self) -> int:
        """Plugin latency in samples that the renderer compensates for.

        The renderer renders ``latency_samples`` extra input samples past
        the user-visible end and discards the first ``latency_samples`` of
        output, so that audio is time-aligned with MIDI tempo positions.
        Read this if you are wrapping the renderer and need to know how
        many samples of pre-roll the plugin reported.
        """
        return self._latency

    def reset(self):
        """Reset renderer to beginning."""
        self._current_sample = 0
        self._event_idx = 0
        self._consecutive_silent = 0
        self._auto_tail_finished = False
        self._skip_remaining = self._latency
        self.plugin.reset()

    def render_block(self) -> Optional[AudioBuffer]:
        """Render next block of audio.

        Returns:
            :class:`AudioBuffer` of shape ``(channels, n)`` where
            ``n <= block_size``, or ``None`` if finished. May also return
            ``None`` for early blocks consumed entirely by latency-
            compensation skip. Call ``.as_ndarray()`` on the returned buffer
            if you need a numpy view.
        """
        if self.is_finished:
            return None

        # Determine block size against the *internal* render bound (which
        # includes the latency tail). User-visible output is bounded by
        # _total_samples, but we render _render_samples to capture the
        # plugin's pre-roll latency.
        remaining = self._render_samples - self._current_sample
        this_block_size = min(self.block_size, remaining)

        # Collect MIDI events for this block
        block_events = []
        while self._event_idx < len(self._events_with_samples):
            sample_pos, event = self._events_with_samples[self._event_idx]
            if sample_pos >= self._current_sample + this_block_size:
                break

            offset = sample_pos - self._current_sample
            offset = max(0, min(offset, this_block_size - 1))

            midi_tuple = _event_to_midi_tuple(event, offset)
            if midi_tuple:
                block_events.append(midi_tuple)

            self._event_idx += 1

        # Push the playhead before processing. The renderer already parses the
        # file's tempo map to place events, but never told the plugin about it:
        # anything tempo-synced (a synced delay, an arpeggiator, an LFO) ran at
        # its own default tempo with the playhead stuck at sample 0, so a
        # rendered MIDI file did not match the file's own tempo.
        if self._transport is not None:
            seconds = self._current_sample / self.sample_rate
            beats, bpm = _seconds_to_beats_and_bpm(seconds, self._tempo_map, self._tpq)
            self._transport.set_transport(
                bpm=bpm,
                position_samples=self._current_sample,
                position_beats=beats,
                is_playing=True,
            )

        # Clear the persistent input buffer (zero silent input for this block).
        self._input_buffer.clear()

        if this_block_size < self.block_size:
            # Last (partial) block: allocate fresh AudioBuffers of the
            # correct size. Plugin.process_midi consumes them via DLPack.
            in_slice = AudioBuffer(self._in_channels, this_block_size)
            out_slice = AudioBuffer(self._out_channels, this_block_size)
            self.plugin.process_midi(in_slice, out_slice, block_events)
            result = out_slice
        else:
            # Full block: reuse the persistent buffers.
            self.plugin.process_midi(
                self._input_buffer, self._output_buffer, block_events
            )
            # Copy the output before the next iteration overwrites it.
            result = self._output_buffer.copy()

        self._current_sample += this_block_size

        # Latency compensation: discard the first _latency samples of output.
        # If this whole block falls inside the skip region, return None and
        # let the caller loop again. Otherwise trim the leading skip portion.
        if self._skip_remaining > 0:
            n = result.frames
            if n <= self._skip_remaining:
                self._skip_remaining -= n
                return None
            # AudioBuffer slice (copy) -- always contiguous, always c_contig.
            result = result[:, self._skip_remaining :]
            self._skip_remaining = 0

        # Auto-tail detection runs against the post-skip (user-visible)
        # output. The MIDI-end check is in input-sample space, but we
        # subtract the latency offset so "after MIDI" matches the
        # user-visible timeline. magnitude() is JUCE-backed (no numpy).
        if (
            self._auto_tail
            and self._current_sample > self._midi_end_samples + self._latency
        ):
            peak = result.magnitude()
            if peak < self._tail_threshold:
                self._consecutive_silent += 1
                if self._consecutive_silent >= _AUTO_TAIL_SILENT_BLOCKS:
                    self._auto_tail_finished = True
            else:
                self._consecutive_silent = 0

        return result

    def render_all(
        self,
        dtype: Optional[type] = None,
        as_: type | None = None,
    ) -> "AudioBuffer | np.ndarray":
        """Render all remaining audio.

        Args:
            dtype: When ``as_=numpy.ndarray``, the dtype of the returned
                array (``np.float32`` or ``np.float64``). Ignored for the
                ``AudioBuffer`` path (always float32). Requires numpy
                installed.
            as_: Container type for the returned audio. ``AudioBuffer``
                (default, no numpy required) or ``numpy.ndarray``
                (requires numpy installed).

        Returns:
            An ``AudioBuffer`` or ``numpy.ndarray`` of shape
            ``(channels, remaining_samples)``.
        """
        # Pre-allocate against the renderer's known upper bound, then write
        # blocks directly into slices. AudioBuffer.__setitem__ accepts
        # AudioBuffer sources via DLPack with no numpy involvement.
        remaining = max(0, self._render_samples - self._current_sample)
        out = AudioBuffer(self._out_channels, remaining)
        written = 0
        while not self.is_finished:
            block = self.render_block()
            if block is None:
                continue
            n = block.frames
            if written + n > remaining:
                n = remaining - written
                if n <= 0:
                    break
                block = block[:, :n]
            out[:, written : written + n] = block
            written += n

        if written < remaining:
            out = out[:, :written]  # trim

        if as_ is None or as_ is AudioBuffer:
            return out
        # numpy-typed return: lazy-import numpy.
        try:
            import numpy as np
        except ImportError as e:
            raise ImportError(
                "render_all(as_=numpy.ndarray) requires numpy. Install "
                "minihost with: 'pip install minihost[numpy]'."
            ) from e
        if as_ is np.ndarray:
            arr = np.asarray(out)
            if dtype is not None and dtype != np.float32:
                arr = arr.astype(dtype)
            return arr
        raise TypeError(f"as_ must be AudioBuffer or numpy.ndarray, got {as_!r}")
