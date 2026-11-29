"""``MeasureStreamWorker``: the real measuring engine of the GUI (layer 5).

It is a ``CaptureStreamWorker`` (same device handling, waveform ~30/s, level ~10/s and
capture health ~2/s, capture in a child process) plus a per-session hook that runs in the
reader thread:

* every ``ANALYSIS_PERIOD_S`` (0.25 s, i.e. 4 updates per second) a ``MeasurementSession``
  (``adv_tg.core.session``) processes the new audio in a separate analysis process
  (``adv_tg.audio.analysis_process``; in the reader thread if it cannot start, or with
  ``ADV_TG_ANALYSIS_INPROC=1``) and ``telemetry_ready`` carries the figures (``BeatTelemetry``; NaN while a figure is not available) and the last beat for the
  oscilloscope (band-passed for display only, with its real P1/P2/P3 instants);
* every ``DRIFT_PERIOD_S`` (1 s) ``drift_updated`` and ``clock_info`` report the ADC clock
  correction applied to the rate: the stored calibration of the device
  (``adv_tg.utils.adc_calibration``) or the live estimate against the OS clock, whichever
  is more precise;
* the session is recorded to a temporary FLAC (24 bits, tags with the device, the date and
  the calibration) that ``take_recording`` hands to the GUI when the user saves it; it is
  deleted at the next start and at shutdown.

Cost: ~9 ms per update on a CM18 take (detector + metrics), in the analysis process. In the
GUI process it blocked the GUI thread up to 60 ms (see ``adv_tg.audio.analysis_process``); the
reader thread now only forwards the new samples and unpickles the snapshots.

Replay mode (no microphone): ``ADV_TG_REPLAY_FILE=/path/take.flac adv-tg`` makes every
hardware device replay that file in real time (its sample rate must match the one selected
in the GUI). The calibration stored in the file's tags is applied and nothing is recorded.
"""

from __future__ import annotations

import math
import os
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

import numpy as np
from PyQt6.QtCore import QObject

from adv_tg import native_bridge as _nb
from adv_tg.audio.analysis_process import LocalAnalyzer, ProcessAnalyzer
from adv_tg.audio.file_replay import FileReplay
from adv_tg.audio.live_runtime import (
    LiveRuntimeStatus,
    NativeLiveRuntime,
    input_device_name,
)
from adv_tg.core.adc_clock import PPM_TO_S_PER_DAY, AdcDrift, ClockLevel, drift_from_tags
from adv_tg.core.metrics import AMPLITUDE_ONE_PARITY_PREFIX
from adv_tg.core.models import BeatEvent, BeatTelemetry, WatchConfig
from adv_tg.core.sample_stream import SamplesOverwritten, SampleStream
from adv_tg.core.session import SessionConfig, SessionSnapshot
from adv_tg.ui.capture_worker import (
    BUFFER_S,
    PRIMARY_BLOCKSIZE,
    PRIMARY_LATENCY,
    WAVEFORM_BINS,
    WAVEFORM_WINDOW_S,
    CaptureFactory,
    CaptureStreamWorker,
    StreamFactory,
    _default_capture_factory,
)
from adv_tg.utils.adc_calibration import CalibrationStore, CalibrationStoreError, recording_tags
from adv_tg.utils.audio_files import AudioWriter, read_mono, read_tags
from adv_tg.utils.debugger import Debugger

__all__ = [
    "ANALYSIS_PERIOD_S",
    "DRIFT_PERIOD_S",
    "REPLAY_ENV_VAR",
    "MeasureStreamWorker",
    "snapshot_to_telemetry",
]

_dbg = Debugger.get(__name__)
logger = _dbg.logger

ANALYSIS_PERIOD_S: float = 0.25
FEED_PERIOD_S: float = 0.125
DRIFT_PERIOD_S: float = 1.0
REPLAY_ENV_VAR: str = "ADV_TG_REPLAY_FILE"
INPROC_ENV_VAR: str = "ADV_TG_ANALYSIS_INPROC"
FINISH_TIMEOUT_S: float = 1.5
SPAN_S: float = 30.0
#: Displayed tic/tac amplitudes further apart than this raise a warning.
AMP_MISMATCH_DEG: float = 20.0
_AMP_MISMATCH_PREFIX = "amplitud de tic y tac distinta"
_ORIG_FILE_REPLAY = FileReplay


def analysis_in_separate_process() -> bool:
    """False in Phase 2+: analysis runs in the single-process C++20 runtime (no child, no GIL)."""
    return False


def replay_file() -> Path | None:
    """File to replay instead of the microphone (``ADV_TG_REPLAY_FILE``), or None."""
    value = os.environ.get(REPLAY_ENV_VAR, "").strip()
    if not value:
        return None
    p = Path(value).expanduser()
    if p.is_file():
        return p
    if getattr(sys, "frozen", False) and hasattr(sys, "_MEIPASS"):
        meipass = Path(sys._MEIPASS)
        filename = p.name
        for cand in (
            meipass / value,
            meipass / "docs" / "samples" / filename,
            meipass.parent / "Resources" / value,
            meipass.parent / "Resources" / "docs" / "samples" / filename,
        ):
            if cand.is_file():
                return cand
    return p


def device_name(device_id: int | None) -> str | None:
    """PortAudio name of an input device (``None`` = default input), or None if unknown."""
    return input_device_name(device_id)


def snapshot_to_telemetry(snap: SessionSnapshot, fs: float) -> BeatTelemetry:
    """GUI model of a session snapshot (instants in seconds of the ADC clock).

    The figures are the displayed ones (``SessionSnapshot.display``, median of the last
    updates); the uncertainties come from the latest metrics.
    """
    m = snap.metrics
    shown = snap.display
    beats: list[BeatEvent] = []
    b = snap.last_beat
    if b is not None and snap.waveform.size:
        beats.append(
            BeatEvent(
                timestamp_p1=b.p1 / fs,
                timestamp_p2=b.p2 / fs,
                timestamp_p3=b.p3 / fs,
                peak_energy=float(np.max(np.abs(snap.waveform))),
                raw_waveform=snap.waveform,
                waveform_start_s=snap.waveform_start / fs,
            )
        )
    # The tic/tac amplitude mismatch of a single update is usually a template glitch (see
    # adv_tg.core.session): warn only when it persists in the displayed (median) amplitudes.
    amp_warnings = [
        w for w in m.warnings if w.startswith((_AMP_MISMATCH_PREFIX, AMPLITUDE_ONE_PARITY_PREFIX))
    ]
    warnings = [w for w in m.warnings if w not in amp_warnings]
    warnings += list(snap.detector_warnings)
    tic, tac = shown.amplitude_tic_deg, shown.amplitude_tac_deg
    if math.isfinite(tic) and math.isfinite(tac) and abs(tic - tac) > AMP_MISMATCH_DEG:
        if m.amplitude_parity != "both" and amp_warnings:
            warnings.append(amp_warnings[0])  # says which parity is used, and why
        else:
            warnings.append(
                f"amplitud de tic y tac distinta ({tic:.0f}° / {tac:.0f}°): "
                "la amplitud es orientativa"
            )
    if snap.saturated_beats:
        if not snap.normalized and snap.saturated_beats >= 5:
            warnings.append(
                f"{snap.saturated_beats} batimientos saturados: baja la ganancia del micrófono "
                "o activa 'Normalizar audio'"
            )
        else:
            warnings.append(
                f"{snap.saturated_beats} batimientos saturados: baja la ganancia del micrófono"
            )
    return BeatTelemetry(
        rate_spd=shown.rate_s_per_day,
        beat_error_ms=shown.beat_error_ms,
        amplitude_deg=shown.amplitude_deg,
        beat_times_sec=np.empty(0),
        envelope=np.empty(0),
        confidence=float(shown.confidence),
        snr_db=snap.snr_db,
        beats=beats,
        effective_fs=fs * (1.0 + snap.drift.ppm * 1e-6),
        rate_uncertainty_spd=m.rate_uncertainty_s_per_day,
        beat_error_uncertainty_ms=m.beat_error_uncertainty_ms,
        amplitude_indicative=m.amplitude_indicative,
        detection_ratio=snap.detection_ratio,
        usable_ratio=snap.usable_ratio,
        locked=snap.locked,
        saturated_beats=snap.saturated_beats,
        span_s=m.span_s,
        warnings=warnings,
        timing_confidence=float(shown.timing_confidence),
        beat_error_p3_ms=shown.beat_error_p3_ms,
        real_bph=snap.real_bph,
        tape_time_s=snap.tape_time_s,
        tape_offset_ms=snap.tape_offset_ms,
        tape_parity=snap.tape_parity,
        tape_shift_ms=snap.tape_shift_ms,
    )


class _SessionHook:
    """Analysis and recording of one session; every method runs in the reader thread."""

    def __init__(
        self,
        owner: MeasureStreamWorker,
        stream: SampleStream,
        config: SessionConfig,
        record_path: Path | None,
        record_tags: dict[str, str],
        analyzer: LocalAnalyzer | ProcessAnalyzer,
    ) -> None:
        self._owner = owner
        self._stream = stream
        self._fs = float(config.sample_rate)
        self._cal = config.calibration
        self._cal_source = config.calibration_source
        self._analyzer = analyzer  # its session was started by the worker
        self._analyzer_dead = False
        self._next_feed = 0.0
        self._next_analysis = 0.0
        self._next_drift = 0.0
        self._record_path = record_path
        self._record_tags = record_tags
        self._writer: AudioWriter | None = None
        self._rec_idx = 0
        self._rec_lost = 0
        self._last: SessionSnapshot | None = None
        self.updates = 0
        self.max_update_ms = 0.0

    # ------------------------------------------------------------------ recording
    def on_open(self, capture: Any) -> None:
        if self._record_path is None:
            return
        try:
            self._writer = AudioWriter(
                self._record_path,
                int(round(self._fs)),
                subtype="PCM_24",
                comment="adv_tg GUI",
                tags=self._record_tags,
            ).open()
        except Exception as exc:
            logger.error("No se pudo crear la grabación de la sesión: %s", exc)
            self._writer = None

    def _record(self) -> None:
        w = self._writer
        if w is None:
            return
        total = self._stream.total_samples
        start = max(self._rec_idx, self._stream.oldest_available)
        if start > self._rec_idx:
            self._rec_lost += start - self._rec_idx
        if total <= start:
            return
        try:
            x = self._stream.read(start, total, np.float32)
        except SamplesOverwritten:
            self._rec_lost += total - start
            self._rec_idx = total
            return
        w.write(x)
        self._rec_idx = total

    # ------------------------------------------------------------------ analysis
    def _emit(self, snaps: list[SessionSnapshot]) -> None:
        for snap in snaps:
            self._owner.telemetry_ready.emit(snapshot_to_telemetry(snap, self._fs))
            self.updates += 1
            self._last = snap

    def _check_analyzer(self) -> None:
        a = self._analyzer
        if a.in_process and not self._analyzer_dead and not getattr(a, "alive", True):
            self._analyzer_dead = True
            message = "El proceso de análisis se detuvo: reinicia la sesión"
            logger.error("%s", message)
            self._owner.error_occurred.emit(message)

    def _emit_drift(self) -> None:
        snap = self._last
        if snap is not None:
            d: AdcDrift = snap.drift
            source = snap.drift_source
        elif self._cal is not None:
            d = self._cal
            source = self._cal_source
        else:
            return
        self._owner.drift_updated.emit(
            self._fs * (1.0 + d.ppm * 1e-6), d.ppm, -PPM_TO_S_PER_DAY * d.ppm
        )
        sigma = d.uncertainty_ppm if d.level != ClockLevel.UNCALIBRATED else math.nan
        self._owner.clock_info.emit(sigma, int(d.level), source)

    def tick(self, now: float) -> None:
        t0 = time.perf_counter()
        self._record()
        do_analysis = now >= self._next_analysis
        if do_analysis or now >= self._next_feed:
            self._next_feed = (
                now + FEED_PERIOD_S
                if self._next_feed == 0.0
                else max(self._next_feed + FEED_PERIOD_S, now)
            )
            self._analyzer.feed(self._stream)
        if do_analysis:
            self._next_analysis = max(self._next_analysis + ANALYSIS_PERIOD_S, now)
            self._analyzer.request_update()
        self._emit(self._analyzer.poll())
        self._check_analyzer()
        self.max_update_ms = max(self.max_update_ms, (time.perf_counter() - t0) * 1e3)
        if now >= self._next_drift:
            self._next_drift = max(self._next_drift + DRIFT_PERIOD_S, now)
            self._emit_drift()

    def close(self) -> None:
        try:
            self._record()
            self._analyzer.feed(self._stream)
            self._emit(self._analyzer.finish(FINISH_TIMEOUT_S))  # audio since the last update
            self._emit_drift()
        finally:
            w, self._writer = self._writer, None
            if w is None and self._record_path is not None:  # never opened (device failed)
                self._record_path.unlink(missing_ok=True)
                self._owner._recording_done(self._record_path, 0)
            if w is not None:
                if self._rec_lost:
                    w.tags["ADV_TG_LOST_SAMPLES"] = str(self._rec_lost)
                try:
                    w.close()
                    self._owner._recording_done(self._record_path, w.frames_written)
                except Exception as exc:
                    logger.error("No se pudo cerrar la grabación de la sesión: %s", exc)
            _dbg.process_end(
                "análisis de sesión",
                updates=self.updates,
                analysis_process=self._analyzer.in_process,
                skipped=getattr(self._analyzer, "skipped", 0),
                max_tick_ms=round(self.max_update_ms, 2),
                recorded_lost=self._rec_lost,
            )


class MeasureStreamWorker(CaptureStreamWorker):
    """Hardware engine with measurement (see module docstring).

    Args:
        config: Initial ``WatchConfig``.
        capture_factory: As in ``CaptureStreamWorker`` (default: the device, or the replay
            file when ``ADV_TG_REPLAY_FILE`` is set).
        stream_factory: As in ``CaptureStreamWorker``.
        calibration_store: Where the stored calibrations are read (default: the user's).
        record: Record each session to a temporary FLAC (default True; never in replay).
        analysis_in_process: Analyse in a child process (default: True unless
            ``ADV_TG_ANALYSIS_INPROC`` is set); False analyses in the reader thread.
        parent: Qt parent.
    """

    def __init__(
        self,
        config: WatchConfig | None = None,
        *,
        capture_factory: CaptureFactory | None = None,
        stream_factory: StreamFactory | None = None,
        calibration_store: CalibrationStore | None = None,
        record: bool = True,
        analysis_in_process: bool | None = None,
        parent: QObject | None = None,
    ) -> None:
        self._replay = replay_file() if capture_factory is None else None
        super().__init__(
            config,
            capture_factory=capture_factory,
            stream_factory=stream_factory,
            parent=parent,
        )
        if capture_factory is None:
            self._capture_factory = (
                self._replay_factory if self._replay is not None else _default_capture_factory
            )
        self._store = calibration_store
        self._record = record and self._replay is None
        self._record_enabled = True  # per session, see set_recording_enabled
        self._rec_lock = threading.Lock()
        self._recording: Path | None = None
        self._recording_frames = 0
        self._pending_recording: Path | None = None
        if analysis_in_process is None:
            analysis_in_process = analysis_in_separate_process()
        self._analysis_in_process = bool(analysis_in_process)
        self._analyzer: LocalAnalyzer | ProcessAnalyzer | None = None
        self._live_fs: float = float(self._config.sample_rate)
        self._live_cal: AdcDrift | None = None
        self._live_cal_source: str = "sin calibrar"
        self._live_last_snap: SessionSnapshot | None = None
        self._live_next_drift: float = 0.0
        self._live_rec_path: Path | None = None
        self._live_updates: int = 0

    def _use_native_live(self) -> bool:
        if not super()._use_native_live():
            return False
        if self._analysis_in_process:
            return False
        if self._replay is not None and FileReplay is not _ORIG_FILE_REPLAY:
            return False
        return True

    def _build_live_runtime(self, fs: float) -> NativeLiveRuntime:
        cal, source, name = self._calibration(fs)
        cfg = self._config
        session_cfg = SessionConfig(
            sample_rate=fs,
            bph=float(cfg.bph),
            lift_angle_deg=None if cfg.quartz else float(cfg.lift_angle),
            quartz=cfg.quartz,
            normalize=cfg.normalize,
            span_s=SPAN_S,
            calibration=cal,
            calibration_source=source,
        )
        self.discard_recording()
        path: Path | None = None
        tags: dict[str, str] = {}
        if self._record and self._record_enabled:
            fd, tmp = tempfile.mkstemp(prefix="adv_tg_sesion_", suffix=".flac")
            os.close(fd)
            path = Path(tmp)
            try:
                tags, _ = recording_tags(name, int(round(fs)), self._store)
            except CalibrationStoreError:
                tags, _ = recording_tags(None, int(round(fs)))
            tags["ADV_TG_BPH"] = str(cfg.bph)
            if cfg.quartz:
                tags["ADV_TG_QUARTZ"] = "1"
            else:
                tags["ADV_TG_LIFT_ANGLE"] = f"{cfg.lift_angle:g}"
            if cfg.normalize:
                tags["ADV_TG_NORMALIZE"] = "1"
            with self._rec_lock:
                self._pending_recording = path
        self._live_fs = fs
        self._live_cal = cal
        self._live_cal_source = source
        self._live_last_snap = None
        self._live_next_drift = 0.0
        self._live_rec_path = path
        self._live_updates = 0
        _dbg.process_start(
            "análisis de sesión (LiveRuntime C++)",
            device=name,
            bph=cfg.bph,
            lift=cfg.lift_angle,
            fs=fs,
            normalize=cfg.normalize,
            calibration=source,
            recording=str(path) if path else None,
        )
        src_kind = _nb.LIVE_SOURCE_FILE if self._replay is not None else _nb.LIVE_SOURCE_DEVICE
        return NativeLiveRuntime(
            mode=_nb.LIVE_MODE_MEASURE,
            source=src_kind,
            sample_rate=fs,
            bph=float(cfg.bph),
            session_config=session_cfg,
            device_id=self._device_id,
            blocksize=PRIMARY_BLOCKSIZE,
            high_latency=(PRIMARY_LATENCY == "high"),
            buffer_s=BUFFER_S,
            analysis_period_s=ANALYSIS_PERIOD_S,
            waveform_window_s=WAVEFORM_WINDOW_S,
            waveform_bins=WAVEFORM_BINS,
            replay_path=self._replay,
            record_path=path,
            record_tags=tags or None,
        )

    def _emit_live_drift(self) -> None:
        snap = self._live_last_snap
        if snap is not None:
            d: AdcDrift = snap.drift
            source = snap.drift_source
        elif self._live_cal is not None:
            d = self._live_cal
            source = self._live_cal_source
        else:
            return
        self.drift_updated.emit(
            self._live_fs * (1.0 + d.ppm * 1e-6), d.ppm, -PPM_TO_S_PER_DAY * d.ppm
        )
        sigma = d.uncertainty_ppm if d.level != ClockLevel.UNCALIBRATED else math.nan
        self.clock_info.emit(sigma, int(d.level), source)

    def _on_live_poll(self, rt: NativeLiveRuntime, status: LiveRuntimeStatus, now: float) -> None:
        for snap in rt.poll_snapshots():
            self.telemetry_ready.emit(snapshot_to_telemetry(snap, self._live_fs))
            self._live_updates += 1
            self._live_last_snap = snap
        if now >= self._live_next_drift:
            self._live_next_drift = max(self._live_next_drift + DRIFT_PERIOD_S, now)
            self._emit_live_drift()

    def _on_live_finish(self, rt: NativeLiveRuntime, status: LiveRuntimeStatus) -> None:
        for snap in rt.poll_snapshots():
            self.telemetry_ready.emit(snapshot_to_telemetry(snap, self._live_fs))
            self._live_updates += 1
            self._live_last_snap = snap
        self._emit_live_drift()
        rec_path, self._live_rec_path = self._live_rec_path, None
        if rec_path is not None:
            if status.recorded_frames <= 0:
                rec_path.unlink(missing_ok=True)
            self._recording_done(rec_path, int(status.recorded_frames))
        _dbg.process_end(
            "análisis de sesión (LiveRuntime C++)",
            updates=self._live_updates,
            max_analysis_ms=round(status.max_analysis_ms, 2),
            recorded_lost=status.recorded_lost,
        )

    def update_watch_config(self, config: WatchConfig) -> None:
        """Store the config; BPH / lift angle changes apply to the next session (warned)."""
        old = self._config
        changed = (config.bph, config.lift_angle, config.quartz) != (
            old.bph,
            old.lift_angle,
            old.quartz,
        )
        if self._active and changed:
            message = (
                f"El cambio a {config.bph} A/h y {config.lift_angle:g}° se aplicará en la "
                "próxima sesión"
            )
            logger.warning("%s", message)
            self.error_occurred.emit(message)
        super().update_watch_config(config)

    # ------------------------------------------------------------------ replay
    def _replay_factory(self, stream: SampleStream, **_kwargs: Any) -> FileReplay:
        path = self._replay
        assert path is not None
        fs, x = read_mono(path)
        if int(fs) != int(round(stream.sample_rate)):
            raise ValueError(
                f"el archivo '{path.name}' está a {fs} Hz; elige esa frecuencia de muestreo"
            )
        return FileReplay(stream, np.ascontiguousarray(x, dtype=np.float32), 1024)

    @property
    def replay_path(self) -> Path | None:
        """File replayed instead of the microphone (``ADV_TG_REPLAY_FILE``), or None."""
        return self._replay

    # ------------------------------------------------------------------ calibration
    def _calibration(self, fs: float) -> tuple[AdcDrift | None, str, str | None]:
        """``(calibration, source, device name)`` for this session."""
        if self._replay is not None:
            try:
                d = drift_from_tags(read_tags(self._replay))
            except Exception as exc:
                logger.warning("Etiquetas del archivo repetido ilegibles: %s", exc)
                d = None
            if d is None or d.level == ClockLevel.UNCALIBRATED:
                return None, "sin calibrar", f"archivo {self._replay.name}"
            return (
                d,
                f"etiquetas del archivo (nivel {int(d.level)})",
                f"archivo {self._replay.name}",
            )
        name = device_name(self._device_id)
        if name is None:
            return None, "sin calibrar", None
        try:
            cal = (self._store or CalibrationStore()).best(name, int(round(fs)))
        except CalibrationStoreError as exc:
            logger.warning("%s", exc)
            return None, "sin calibrar", name
        if cal is None:
            return None, "sin calibrar", name
        d = cal.effective()
        return d, f"calibración guardada (nivel {int(d.level)}, {cal.measured_at:%Y-%m-%d})", name

    # ------------------------------------------------------------------ analysis
    def _get_analyzer(self) -> LocalAnalyzer | ProcessAnalyzer:
        """Persistent analysis process, or the in-thread fallback."""
        a = self._analyzer
        if isinstance(a, ProcessAnalyzer) and not a.alive:
            a.close()
            a = None
        if a is None:
            if self._analysis_in_process:
                a = ProcessAnalyzer()
            else:
                a = LocalAnalyzer()
            self._analyzer = a
        return a

    def _start_analyzer(
        self, config: SessionConfig, capacity: int
    ) -> LocalAnalyzer | ProcessAnalyzer:
        a = self._get_analyzer()
        try:
            a.start(config, capacity)
            return a
        except Exception as exc:
            logger.error(
                "No se pudo iniciar el proceso de análisis (%s); se analiza en el hilo", exc
            )
            a.close()
            self._analyzer = LocalAnalyzer()
            return self._analyzer

    @property
    def analysis_in_process(self) -> bool:
        """The current/last session is analysed in a child process."""
        return bool(self._analyzer is not None and self._analyzer.in_process)

    # ------------------------------------------------------------------ hook
    def _make_hook(self, fs: float, stream: SampleStream) -> _SessionHook:
        cal, source, name = self._calibration(fs)
        cfg = self._config
        session_cfg = SessionConfig(
            sample_rate=fs,
            bph=float(cfg.bph),
            lift_angle_deg=None if cfg.quartz else float(cfg.lift_angle),
            quartz=cfg.quartz,
            normalize=cfg.normalize,
            span_s=SPAN_S,
            calibration=cal,
            calibration_source=source,
        )
        self.discard_recording()
        path: Path | None = None
        tags: dict[str, str] = {}
        if self._record and self._record_enabled:
            fd, tmp = tempfile.mkstemp(prefix="adv_tg_sesion_", suffix=".flac")
            os.close(fd)
            path = Path(tmp)
            try:
                tags, _ = recording_tags(name, int(round(fs)), self._store)
            except CalibrationStoreError:
                tags, _ = recording_tags(None, int(round(fs)))
            tags["ADV_TG_BPH"] = str(cfg.bph)
            if cfg.quartz:
                tags["ADV_TG_QUARTZ"] = "1"
            else:
                tags["ADV_TG_LIFT_ANGLE"] = f"{cfg.lift_angle:g}"
            if cfg.normalize:
                tags["ADV_TG_NORMALIZE"] = "1"
            with self._rec_lock:
                self._pending_recording = path
        _dbg.process_start(
            "análisis de sesión",
            device=name,
            bph=cfg.bph,
            lift=cfg.lift_angle,
            fs=fs,
            normalize=cfg.normalize,
            calibration=source,
            recording=str(path) if path else None,
        )
        analyzer = self._start_analyzer(session_cfg, stream.capacity)
        return _SessionHook(self, stream, session_cfg, path, tags, analyzer)

    # ------------------------------------------------------------------ recording
    def _recording_done(self, path: Path | None, frames: int) -> None:
        """Called from the reader thread when the session file is complete."""
        with self._rec_lock:
            if path is None or path != self._pending_recording:
                return
            self._pending_recording = None
            self._recording = path if frames > 0 else None
            self._recording_frames = frames
        if frames <= 0 and path is not None:
            path.unlink(missing_ok=True)

    def set_recording_enabled(self, enabled: bool) -> None:
        """Record the next sessions or not (the GUI disables it for long tests)."""
        self._record_enabled = bool(enabled)

    @property
    def recording_path(self) -> Path | None:
        """The last finished session's recording (still owned by the worker), or None."""
        with self._rec_lock:
            path = self._recording
        return path if path is not None and path.exists() else None

    @property
    def has_recording(self) -> bool:
        """True when the last finished session left a recording to save."""
        with self._rec_lock:
            return self._recording is not None and self._recording.exists()

    def take_recording(self) -> Path | None:
        """Hand over the last session's FLAC (the caller moves or deletes it)."""
        with self._rec_lock:
            path, self._recording = self._recording, None
        return path if path is not None and path.exists() else None

    def discard_recording(self) -> None:
        """Delete the last session's temporary recording, if any."""
        path = self.take_recording()
        if path is not None:
            path.unlink(missing_ok=True)

    def shutdown(self) -> None:
        super().shutdown()
        analyzer, self._analyzer = self._analyzer, None
        if analyzer is not None:
            analyzer.close()
        self.discard_recording()
        with self._rec_lock:
            pending, self._pending_recording = self._pending_recording, None
        if pending is not None:
            pending.unlink(missing_ok=True)
