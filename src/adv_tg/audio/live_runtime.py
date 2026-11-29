"""Single-process multi-threaded C++20 live runtime wrapper (Phase 2).

Wraps ``advtg_live_*`` in ``libadvtg_native`` so the GUI consumes audio capture,
``MeasurementSession`` updates (4-8 Hz), GPS PPS calibration, optional FLAC recording,
smooth-scrolling live waveforms and input levels from ONE thread without child processes,
without ``pickle``, and without GIL contention.
"""

from __future__ import annotations

import ctypes
import math
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
from numpy.typing import NDArray

from adv_tg import native_bridge as _nb
from adv_tg.core.adc_clock import AdcDrift, ClockLevel, host_clock
from adv_tg.core.beat_detector import BeatDetector
from adv_tg.core.beat_types import Beat
from adv_tg.core.metrics import metrics_from_native
from adv_tg.core.native_session import _drift_from_struct, _drift_to_struct
from adv_tg.core.pps import PpsEstimate
from adv_tg.core.sample_stream import SampleStream
from adv_tg.core.session import DisplayFigures, SessionConfig, SessionSnapshot

__all__ = [
    "LIVE_RUNTIME_SYMBOLS",
    "LiveLevel",
    "LiveRuntimeStatus",
    "NativeLiveRuntime",
    "input_device_name",
    "live_runtime_available",
]

LIVE_RUNTIME_SYMBOLS = (
    "advtg_live_config_default",
    "advtg_live_create",
    "advtg_live_destroy",
    "advtg_live_start",
    "advtg_live_stop",
    "advtg_live_stream",
    "advtg_live_external_finish",
    "advtg_live_status_get",
    "advtg_live_poll_snapshot",
    "advtg_live_snapshot_waveform",
    "advtg_live_snapshot_tape",
    "advtg_live_snapshot_metric_windows",
    "advtg_live_snapshot_metric_warnings",
    "advtg_live_snapshot_detector_warnings",
    "advtg_live_poll_pps",
    "advtg_live_pps_residuals",
    "advtg_live_read_waveform",
    "advtg_live_read_level",
    "advtg_live_last_error",
)


def live_runtime_available() -> bool:
    """True when the native C++20 engine exports the Phase 2 ``LiveRuntime`` API."""
    return _nb.have(*LIVE_RUNTIME_SYMBOLS)


def input_device_name(device_id: int | None) -> str | None:
    """PortAudio name of an input device via native C++ (no ``sounddevice`` import)."""
    if _nb.have("advtg_input_device_name"):
        _nb.ensure_portaudio_hint()
        lib = _nb.lib()
        assert lib is not None
        dev = -1 if device_id is None else int(device_id)
        buf = ctypes.create_string_buffer(256)
        n = int(lib.advtg_input_device_name(dev, buf, len(buf)))
        if n > 0:
            if n >= len(buf):
                buf = ctypes.create_string_buffer(n + 1)
                lib.advtg_input_device_name(dev, buf, len(buf))
            name = buf.value.decode("utf-8", errors="replace").strip()
            return name or None
        if n == 0:
            return None
    try:
        from adv_tg.audio.capture import load_sounddevice

        info = load_sounddevice().query_devices(device_id, "input")
        return str(info["name"]).strip() or None
    except Exception:
        return None


@dataclass(frozen=True, slots=True)
class LiveLevel:
    peak_dbfs: float
    rms_dbfs: float
    saturated: bool
    valid: bool


@dataclass(frozen=True, slots=True)
class LiveRuntimeStatus:
    state: int
    active: bool
    exhausted: bool
    open_blocksize: int
    open_high_latency: bool
    channels: int
    actual_sample_rate: float
    ingest_ratio: float
    total_samples: int
    stream_blocks: int
    status_flags: int
    callbacks: int
    callback_errors: int
    max_callback_us: float
    snapshot_seq: int
    updates: int
    snapshots_dropped: int
    max_analysis_ms: float
    recorded_frames: int
    recorded_lost: int
    pps_lost_samples: int
    has_pps: bool
    error: str


def _text(fn: Any, h: ctypes.c_void_p) -> tuple[str, ...]:
    need = int(fn(h, None, 0))
    if need <= 0:
        return ()
    buf = ctypes.create_string_buffer(need + 1)
    fn(h, buf, need + 1)
    return tuple(buf.value.decode("utf-8", errors="replace").split("\n"))


def _pps_from_native(
    est: _nb.NativePpsEstimateStruct, t_s: NDArray[np.float64], res_us: NDArray[np.float64]
) -> PpsEstimate:
    d = est.drift
    note = est.note.decode("utf-8", errors="replace")
    if int(d.level) == ClockLevel.UNCALIBRATED:
        drift = AdcDrift.uncalibrated(note)
    else:
        methods = ("none", "host-envelope", "reference", "manual", "pps")
        m_idx = int(d.method)
        method = methods[m_idx] if 0 <= m_idx < len(methods) else "pps"
        drift = AdcDrift(
            ppm=float(d.ppm),
            sigma_ppm=float(d.sigma_ppm),
            systematic_ppm=float(d.systematic_ppm),
            level=ClockLevel(int(d.level)),
            method=method,
            span_s=float(d.span_s),
            n_points=int(d.n_points),
            n_segments=int(d.n_segments),
            residual_us=float(d.residual_us),
            note=note,
        )
    return PpsEstimate(
        drift=drift,
        pulses=int(est.pulses),
        used=int(est.used),
        missing=int(est.missing),
        jumps=int(est.jumps),
        rejected=int(est.rejected),
        span_s=float(est.span_s),
        jitter_us=float(est.jitter_us),
        excess=float(est.excess),
        ready=bool(est.ready),
        t_s=t_s,
        residual_us=res_us,
    )


class NativeLiveRuntime:
    """Managed wrapper around ``advtg_live_runtime*``."""

    def __init__(
        self,
        *,
        mode: int,
        source: int,
        sample_rate: float,
        bph: float = 28800.0,
        session_config: SessionConfig | None = None,
        device_id: int | None = None,
        blocksize: int = 1024,
        high_latency: bool = True,
        buffer_s: float = 10.0,
        analysis_period_s: float = 0.25,
        waveform_window_s: float = 0.6,
        waveform_bins: int = 960,
        replay_path: Path | str | None = None,
        replay_speed: float = 1.0,
        record_path: Path | str | None = None,
        record_tags: dict[str, str] | None = None,
        synth_params: dict[str, Any] | None = None,
    ) -> None:
        if not live_runtime_available():
            raise RuntimeError("el motor nativo no exporta advtg_live_*")
        _nb.ensure_portaudio_hint()
        _nb.ensure_sndfile_hint()
        lib = _nb.lib()
        assert lib is not None

        fs = float(sample_rate)
        self._fs = fs
        self._bins = int(waveform_bins)
        self._session_cfg = session_config
        self._handle: ctypes.c_void_p | None = None

        c = _nb.NativeLiveConfigStruct()
        lib.advtg_live_config_default(ctypes.byref(c), fs, float(bph))
        c.mode = int(mode)
        c.source = int(source)
        c.device_id = -1 if device_id is None else int(device_id)
        c.blocksize = int(blocksize)
        c.high_latency = 1 if high_latency else 0
        c.waveform_bins = int(waveform_bins)
        c.buffer_s = float(buffer_s)
        c.analysis_period_s = float(analysis_period_s)
        c.waveform_window_s = float(waveform_window_s)
        c.replay_speed = float(replay_speed)
        c.perf_offset_ns = int(time.perf_counter_ns() - int(lib.advtg_steady_now_ns()))

        if session_config is not None:
            sc = c.session
            sc.sample_rate = float(session_config.sample_rate)
            sc.bph = float(session_config.bph)
            sc.lift_angle_deg = (
                float(session_config.lift_angle_deg)
                if session_config.lift_angle_deg is not None
                else math.nan
            )
            sc.quartz = int(bool(session_config.quartz))
            sc.normalize = int(bool(session_config.normalize))
            sc.span_s = float(session_config.span_s)
            sc.window_s = float(session_config.window_s)
            sc.live_clock = int(bool(session_config.live_clock))
            sc.display_pre_ms = float(session_config.display_pre_ms)
            sc.display_post_ms = float(session_config.display_post_ms)
            wall, mono = host_clock("time"), host_clock("perf_counter")
            sc.wall_clock_disciplined = int(wall.disciplined)
            sc.wall_clock_sigma_ppm = float(wall.sigma_ppm)
            sc.mono_clock_disciplined = int(mono.disciplined)
            sc.mono_clock_sigma_ppm = float(mono.sigma_ppm)
            if session_config.calibration is not None:
                sc.has_calibration = 1
                sc.calibration = _drift_to_struct(session_config.calibration)

        if synth_params:
            for k, v in synth_params.items():
                if hasattr(c.synth, k):
                    setattr(c.synth, k, v)

        # Keep byte buffers alive across advtg_live_create (C++ copies strings internally).
        keepalive: list[Any] = []
        if replay_path is not None:
            b = str(replay_path).encode("utf-8")
            keepalive.append(b)
            c.replay_path = b
        if record_path is not None:
            b = str(record_path).encode("utf-8")
            keepalive.append(b)
            c.record_path = b
        if record_tags:
            tag_arr = (_nb.NativeAudioTagStruct * len(record_tags))()
            for i, (k, v) in enumerate(record_tags.items()):
                kb = str(k).encode("utf-8")
                vb = str(v).encode("utf-8")
                keepalive.append((kb, vb))
                tag_arr[i].key = kb
                tag_arr[i].value = vb
            keepalive.append(tag_arr)
            c.record_tags = tag_arr
            c.n_record_tags = len(record_tags)

        h = lib.advtg_live_create(ctypes.byref(c))
        if not h:
            err = lib.advtg_live_last_error(None)
            msg = err.decode("utf-8", errors="replace") if err else "advtg_live_create falló"
            raise ValueError(msg)
        self._handle = ctypes.c_void_p(h)
        cap = max(4096, int(round(fs * float(buffer_s))))
        stream_h = lib.advtg_live_stream(self._handle)
        self.stream: SampleStream = SampleStream.from_native_handle(
            ctypes.c_void_p(stream_h), cap, fs, owner=self
        )

    def __del__(self) -> None:
        self.close()

    def start(self) -> None:
        if self._handle is None:
            raise RuntimeError("LiveRuntime cerrado")
        lib = _nb.lib()
        assert lib is not None
        rc = int(lib.advtg_live_start(self._handle))
        if rc != 0:
            err = lib.advtg_live_last_error(self._handle)
            raise RuntimeError(err.decode("utf-8", errors="replace") if err else f"error {rc}")

    def stop(self) -> None:
        if self._handle is None:
            return
        lib = _nb.lib()
        if lib is not None:
            lib.advtg_live_stop(self._handle)

    def close(self) -> None:
        h = getattr(self, "_handle", None)
        if h is not None:
            self._handle = None
            try:
                lib = _nb.lib()
                if lib is not None:
                    lib.advtg_live_destroy(h)
            except Exception:
                pass

    def external_finish(self, *, exhausted: bool = True, error: str | None = None) -> None:
        if self._handle is None:
            return
        lib = _nb.lib()
        assert lib is not None
        err_b = error.encode("utf-8") if error else None
        lib.advtg_live_external_finish(self._handle, 1 if exhausted else 0, err_b)

    def status(self) -> LiveRuntimeStatus:
        if self._handle is None:
            return LiveRuntimeStatus(
                state=_nb.LIVE_STATE_FINISHED,
                active=False,
                exhausted=False,
                open_blocksize=0,
                open_high_latency=True,
                channels=1,
                actual_sample_rate=self._fs,
                ingest_ratio=1.0,
                total_samples=0,
                stream_blocks=0,
                status_flags=0,
                callbacks=0,
                callback_errors=0,
                max_callback_us=0.0,
                snapshot_seq=0,
                updates=0,
                snapshots_dropped=0,
                max_analysis_ms=0.0,
                recorded_frames=0,
                recorded_lost=0,
                pps_lost_samples=0,
                has_pps=False,
                error="",
            )
        lib = _nb.lib()
        assert lib is not None
        st = _nb.NativeLiveStatusStruct()
        lib.advtg_live_status_get(self._handle, ctypes.byref(st))
        return LiveRuntimeStatus(
            state=int(st.state),
            active=bool(st.active),
            exhausted=bool(st.exhausted),
            open_blocksize=int(st.open_blocksize),
            open_high_latency=bool(st.open_high_latency),
            channels=int(st.channels),
            actual_sample_rate=float(st.actual_sample_rate),
            ingest_ratio=float(st.ingest_ratio),
            total_samples=int(st.total_samples),
            stream_blocks=int(st.stream_blocks),
            status_flags=int(st.status_flags),
            callbacks=int(st.callbacks),
            callback_errors=int(st.callback_errors),
            max_callback_us=float(st.max_callback_us),
            snapshot_seq=int(st.snapshot_seq),
            updates=int(st.updates),
            snapshots_dropped=int(st.snapshots_dropped),
            max_analysis_ms=float(st.max_analysis_ms),
            recorded_frames=int(st.recorded_frames),
            recorded_lost=int(st.recorded_lost),
            pps_lost_samples=int(st.pps_lost_samples),
            has_pps=bool(st.has_pps),
            error=st.error.decode("utf-8", errors="replace"),
        )

    def poll_snapshots(self) -> list[SessionSnapshot]:
        """Drain every queued ``SessionSnapshot`` from the C++ ring buffer."""
        if self._handle is None:
            return []
        lib = _nb.lib()
        assert lib is not None
        h = self._handle
        out: list[SessionSnapshot] = []
        snap = _nb.NativeSnapshotStruct()
        while int(lib.advtg_live_poll_snapshot(h, ctypes.byref(snap))) == 1:
            out.append(self._unpack_snapshot(lib, h, snap))
        return out

    def _unpack_snapshot(
        self, lib: ctypes.CDLL, h: ctypes.c_void_p, snap: _nb.NativeSnapshotStruct
    ) -> SessionSnapshot:
        nw = int(lib.advtg_live_snapshot_metric_windows(h, None, 0))
        wbuf = (_nb.NativeWindowRateStruct * max(1, nw))()
        if nw:
            lib.advtg_live_snapshot_metric_windows(h, wbuf, nw)
        need = int(lib.advtg_live_snapshot_metric_warnings(h, None, 0))
        mbuf = ctypes.create_string_buffer(max(1, need + 1))
        if need:
            lib.advtg_live_snapshot_metric_warnings(h, mbuf, need + 1)
        metrics = metrics_from_native(snap.metrics, [wbuf[i] for i in range(nw)], mbuf.value)

        n_wave = int(snap.waveform_len)
        wave = np.empty(n_wave, dtype=np.float64)
        if n_wave:
            lib.advtg_live_snapshot_waveform(h, _nb.ptr(wave), n_wave)
        n_tape = int(snap.tape_len)
        tt = np.empty(n_tape, dtype=np.float64)
        to = np.empty(n_tape, dtype=np.float64)
        tp = np.empty(n_tape, dtype=np.int8)
        if n_tape:
            lib.advtg_live_snapshot_tape(h, _nb.ptr(tt), _nb.ptr(to), _nb.ptr(tp), n_tape)

        last: Beat | None = None
        if snap.has_last_beat:
            one = (_nb.NativeBeatStruct * 1)(snap.last_beat)
            last = BeatDetector._native_unpack_beats(one, 1)[0]

        live = _drift_from_struct(snap.live_drift)
        src = int(snap.drift_source)
        cfg = self._session_cfg
        if src == 1 and cfg is not None and cfg.calibration is not None:
            drift, source = (
                cfg.calibration,
                cfg.calibration_source or "calibración guardada",
            )
        elif src == 2:
            field = "wall_ns" if int(snap.clock_field) == 1 else "host_ns"
            drift, source = live, f"en vivo ({field}, {live.span_s:.0f} s)"
        else:
            drift, source = AdcDrift.uncalibrated(), "sin calibrar"

        d = snap.display
        display = DisplayFigures(
            rate_s_per_day=float(d.rate_s_per_day),
            beat_error_ms=float(d.beat_error_ms),
            beat_error_p3_ms=float(d.beat_error_p3_ms),
            amplitude_deg=float(d.amplitude_deg),
            amplitude_tic_deg=float(d.amplitude_tic_deg),
            amplitude_tac_deg=float(d.amplitude_tac_deg),
            confidence=float(d.confidence),
            timing_confidence=float(d.timing_confidence),
        )
        return SessionSnapshot(
            metrics=metrics,
            new_beats=int(snap.new_beats),
            beats_total=int(snap.beats_total),
            last_beat=last,
            waveform=wave,
            waveform_start=float(snap.waveform_start),
            snr_db=float(snap.snr_db),
            detection_ratio=float(snap.detection_ratio),
            usable_ratio=float(snap.usable_ratio),
            saturated_beats=int(snap.saturated_beats),
            locked=bool(snap.locked),
            drift=drift,
            drift_source=source,
            live_drift=live,
            audio_s=float(snap.audio_s),
            detector_warnings=_text(lib.advtg_live_snapshot_detector_warnings, h),
            real_bph=float(snap.real_bph),
            display=display,
            tape_time_s=tt,
            tape_offset_ms=to,
            tape_parity=tp,
            tape_shift_ms=(float(snap.tape_shift_ms[0]), float(snap.tape_shift_ms[1])),
            normalized=bool(snap.normalized),
        )

    def poll_pps(self) -> PpsEstimate | None:
        """Return a new ``PpsEstimate`` if updated since the previous call, else None."""
        if self._handle is None:
            return None
        lib = _nb.lib()
        assert lib is not None
        est = _nb.NativePpsEstimateStruct()
        if int(lib.advtg_live_poll_pps(self._handle, ctypes.byref(est))) != 1:
            return None
        nr = int(lib.advtg_live_pps_residuals(self._handle, None, None, 0))
        t_s = np.empty(nr, dtype=np.float64)
        res_us = np.empty(nr, dtype=np.float64)
        if nr > 0:
            lib.advtg_live_pps_residuals(self._handle, _nb.ptr(t_s), _nb.ptr(res_us), nr)
        return _pps_from_native(est, t_s, res_us)

    def read_waveform(self) -> tuple[NDArray[np.float64], NDArray[np.float64]] | None:
        """Read the smooth-scrolling live min/max waveform directly from C++."""
        if self._handle is None:
            return None
        lib = _nb.lib()
        assert lib is not None
        cap = 2 * self._bins
        t_ms = np.empty(cap, dtype=np.float64)
        vals = np.empty(cap, dtype=np.float64)
        n = int(lib.advtg_live_read_waveform(self._handle, _nb.ptr(t_ms), _nb.ptr(vals), cap))
        if n <= 0:
            return None
        if n < cap:
            return t_ms[:n].copy(), vals[:n].copy()
        return t_ms, vals

    def read_level(self) -> LiveLevel:
        if self._handle is None:
            return LiveLevel(-math.inf, -math.inf, False, False)
        lib = _nb.lib()
        assert lib is not None
        lvl = _nb.NativeLiveLevelStruct()
        lib.advtg_live_read_level(self._handle, ctypes.byref(lvl))
        return LiveLevel(
            peak_dbfs=float(lvl.peak_dbfs),
            rms_dbfs=float(lvl.rms_dbfs),
            saturated=bool(lvl.saturated),
            valid=bool(lvl.valid),
        )
