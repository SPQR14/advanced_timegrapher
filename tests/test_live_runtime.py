"""Phase 2 tests: single-process multi-threaded C++20 LiveRuntime and GUI worker integration."""

from __future__ import annotations

import math
import time
from pathlib import Path

import numpy as np
import pytest

from adv_tg import native_bridge as _nb
from adv_tg.audio.live_runtime import (
    NativeLiveRuntime,
    input_device_name,
    live_runtime_available,
)
from adv_tg.core.session import SessionConfig
from adv_tg.utils.audio_files import audio_info, read_tags, write_audio
from tests.synth import synth_watch

FS = 48_000
SAMPLES_DIR = Path(__file__).resolve().parents[1] / "docs" / "samples"

pytestmark = pytest.mark.skipif(
    not live_runtime_available(),
    reason="native C++20 engine without Phase 2 LiveRuntime symbols",
)


def _wait_rt_done(rt: NativeLiveRuntime, timeout_s: float = 15.0):
    snaps = []
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        snaps.extend(rt.poll_snapshots())
        st = rt.status()
        if st.state in (_nb.LIVE_STATE_FINISHED, _nb.LIVE_STATE_ERROR):
            snaps.extend(rt.poll_snapshots())
            return st, snaps
        time.sleep(0.02)
    raise TimeoutError("LiveRuntime did not finish in time")


def test_live_runtime_synthetic_measure_waveform_level_and_recording(tmp_path: Path) -> None:
    rec = tmp_path / "rec.flac"
    cfg = SessionConfig(sample_rate=float(FS), bph=28800.0, lift_angle_deg=52.0, live_clock=False)
    rt = NativeLiveRuntime(
        mode=_nb.LIVE_MODE_MEASURE,
        source=_nb.LIVE_SOURCE_SYNTHETIC,
        sample_rate=float(FS),
        bph=28800.0,
        session_config=cfg,
        replay_speed=12.0,
        analysis_period_s=0.15,
        record_path=rec,
        record_tags={"ADV_TG_DEVICE": "Phase2 Synth", "ADV_TG_BPH": "28800"},
        synth_params={
            "rate_s_per_day": 6.0,
            "beat_error_ms": 0.5,
            "amplitude_deg": 270.0,
            "lift_angle_deg": 52.0,
            "snr_db": 35.0,
            "seconds": 15.0,
            "seed": 19,
        },
    )
    rt.start()
    snaps = []
    last_wf = None
    saw_level = False
    deadline = time.monotonic() + 15.0
    while time.monotonic() < deadline:
        snaps.extend(rt.poll_snapshots())
        wf = rt.read_waveform()
        if wf is not None and wf[0].size == 2 * 960:
            last_wf = wf
        lvl = rt.read_level()
        if lvl.valid:
            saw_level = True
            assert math.isfinite(lvl.peak_dbfs) and not lvl.saturated
        st = rt.status()
        if st.state in (_nb.LIVE_STATE_FINISHED, _nb.LIVE_STATE_ERROR):
            snaps.extend(rt.poll_snapshots())
            break
        time.sleep(0.02)

    assert st.state == _nb.LIVE_STATE_FINISHED and st.exhausted
    assert st.error == ""
    assert last_wf is not None and saw_level
    assert last_wf[0][0] == pytest.approx(0.0)
    assert last_wf[0][-1] == pytest.approx(600.0, abs=10.0)
    assert len(snaps) >= 4
    last = snaps[-1]
    assert last.locked and last.detection_ratio > 0.95
    assert last.display.rate_s_per_day == pytest.approx(6.0, abs=0.6)
    assert last.display.beat_error_ms == pytest.approx(0.5, abs=0.08)
    assert last.display.amplitude_deg == pytest.approx(270.0, rel=0.05)
    assert st.recorded_frames > FS * 13
    rt.close()

    info = audio_info(rec)
    assert info.sample_rate == FS and info.subtype == "PCM_24"
    tags = read_tags(rec)
    assert tags["ADV_TG_DEVICE"] == "Phase2 Synth" and tags["ADV_TG_BPH"] == "28800"


def test_live_runtime_file_replay_and_rate_mismatch() -> None:
    sample = SAMPLES_DIR / "nh34.flac"
    if not sample.is_file():
        pytest.skip("docs/samples/nh34.flac missing")
    cfg = SessionConfig(sample_rate=48000.0, bph=21600.0, lift_angle_deg=53.0, live_clock=False)
    rt = NativeLiveRuntime(
        mode=_nb.LIVE_MODE_MEASURE,
        source=_nb.LIVE_SOURCE_FILE,
        sample_rate=48000.0,
        bph=21600.0,
        session_config=cfg,
        replay_path=sample,
        replay_speed=15.0,
        analysis_period_s=0.2,
    )
    rt.start()
    st, snaps = _wait_rt_done(rt, timeout_s=20.0)
    rt.close()
    assert st.state == _nb.LIVE_STATE_FINISHED and st.exhausted and st.error == ""
    assert snaps and snaps[-1].locked and math.isfinite(snaps[-1].display.rate_s_per_day)

    # Mismatched sample rate reports cleanly without crashing.
    bad_cfg = SessionConfig(sample_rate=96000.0, bph=21600.0, lift_angle_deg=53.0, live_clock=False)
    bad = NativeLiveRuntime(
        mode=_nb.LIVE_MODE_MEASURE,
        source=_nb.LIVE_SOURCE_FILE,
        sample_rate=96000.0,
        bph=21600.0,
        session_config=bad_cfg,
        replay_path=sample,
    )
    bad.start()
    st_bad, _ = _wait_rt_done(bad, timeout_s=10.0)
    bad.close()
    assert st_bad.state == _nb.LIVE_STATE_ERROR and "48000 Hz" in st_bad.error


def test_live_runtime_pps_external() -> None:
    true_ppm = 14.5
    period = FS * (1.0 + true_ppm * 1e-6)
    seconds = 14
    rng = np.random.default_rng(7)
    sig = rng.normal(0.0, 1e-3, FS * seconds).astype(np.float32)
    # Continuous-time buzzer bursts with realistic background noise for sub-sample onset accuracy.
    for k in range(seconds):
        t0 = 0.25 * FS + k * period
        i0 = int(math.floor(t0))
        idx = np.arange(i0, min(i0 + 400, sig.size), dtype=np.float64)
        dt = np.maximum(0.0, idx - t0)
        sig[i0 : i0 + idx.size] += (
            0.5
            * np.minimum(dt / 4.0, 1.0)
            * np.exp(-dt / 80.0)
            * np.sin(2.0 * math.pi * 2700.0 * dt / FS)
        ).astype(np.float32)

    rt = NativeLiveRuntime(
        mode=_nb.LIVE_MODE_PPS,
        source=_nb.LIVE_SOURCE_EXTERNAL,
        sample_rate=float(FS),
        buffer_s=15.0,
    )
    rt.start()
    deadline = time.monotonic() + 5.0
    while rt.status().state == _nb.LIVE_STATE_STARTING and time.monotonic() < deadline:
        time.sleep(0.005)
    assert rt.status().state == _nb.LIVE_STATE_RUNNING

    for a in range(0, sig.size, 4096):
        rt.stream.write(sig[a : a + 4096])
    rt.external_finish(exhausted=True)
    st, _ = _wait_rt_done(rt, timeout_s=10.0)
    assert st.state == _nb.LIVE_STATE_FINISHED and st.has_pps
    est = rt.poll_pps()
    rt.close()
    assert est is not None and est.pulses >= 10
    assert est.drift.ppm == pytest.approx(true_ppm, abs=0.3)
    assert est.t_s.size >= 10 and est.residual_us.size == est.t_s.size


def test_live_runtime_capture_only_saturation() -> None:
    rt = NativeLiveRuntime(
        mode=_nb.LIVE_MODE_CAPTURE_ONLY,
        source=_nb.LIVE_SOURCE_EXTERNAL,
        sample_rate=float(FS),
    )
    rt.start()
    rt.stream.write(np.full(4096, 0.99, dtype=np.float32))
    lvl = rt.read_level()
    assert lvl.valid and lvl.saturated and lvl.peak_dbfs >= -1.0
    assert rt.poll_snapshots() == []
    rt.stop()
    rt.close()


def test_measure_worker_uses_single_process_native_live_runtime(
    qtbot, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    pytest.importorskip("PyQt6")
    from adv_tg.core.models import WatchConfig
    from adv_tg.ui import measure_worker as mw
    from adv_tg.ui.measure_worker import MeasureStreamWorker

    x, _ = synth_watch(
        bph=28800, rate_s_per_day=5.0, beat_error_ms=0.4, amplitude_deg=275,
        lift_angle_deg=52, seconds=4, seed=21,
    )  # fmt: skip
    f = write_audio(
        tmp_path / "native_replay.flac",
        x,
        FS,
        tags={
            "ADV_TG_ADC_DRIFT_PPM": "10.0",
            "ADV_TG_ADC_DRIFT_SYSTEMATIC_PPM": "0.2",
            "ADV_TG_ADC_DRIFT_LEVEL": "3",
        },
    )
    monkeypatch.setenv(mw.REPLAY_ENV_VAR, str(f))
    worker = MeasureStreamWorker(WatchConfig(bph=28800, lift_angle=52.0, sample_rate=FS))
    assert not worker.analysis_in_process
    assert worker._use_native_live()

    telemetry = []
    clocks = []
    errors = []
    waveforms = []
    worker.telemetry_ready.connect(telemetry.append)
    worker.clock_info.connect(lambda *a: clocks.append(a))
    worker.error_occurred.connect(errors.append)
    worker.waveform_ready.connect(lambda t, y: waveforms.append((t, y)))

    with qtbot.waitSignal(worker.session_finished, timeout=15000):
        worker.start_stream()
        assert worker._thread is None  # no Python reader QThread, single GUI QTimer
        assert worker._live_rt is not None

    assert errors == []
    assert telemetry and waveforms
    assert clocks and clocks[-1][1] == 3 and "archivo" in clocks[-1][2]
    assert not worker.has_recording  # replay is never recorded
    worker.shutdown()


def test_input_device_name_callable() -> None:
    # Works whether hardware audio devices are present or not (never raises).
    name = input_device_name(None)
    assert name is None or isinstance(name, str)
