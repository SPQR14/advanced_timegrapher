// Phase 2 C++ tests for the single-process multi-threaded LiveRuntime (advtg_live_*).
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "advtg.h"

#ifndef ADVTG_SOURCE_DIR
#  error "ADVTG_SOURCE_DIR must point to the repository"
#endif

namespace fs = std::filesystem;

namespace {

const fs::path kRoot = ADVTG_SOURCE_DIR;

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& tag) {
        path = fs::temp_directory_path() / ("advtg_phase2_" + tag);
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void collect_tag_cb(const char* k, const char* v, void* user) {
    auto* m = static_cast<std::map<std::string, std::string>*>(user);
    if (k && v) (*m)[k] = v;
}

bool wait_finished(advtg_live_runtime* rt, std::vector<advtg_snapshot>* snaps, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    advtg_live_status st{};
    advtg_snapshot snap{};
    while (std::chrono::steady_clock::now() < deadline) {
        while (advtg_live_poll_snapshot(rt, &snap) == 1) {
            if (snaps) snaps->push_back(snap);
        }
        advtg_live_status_get(rt, &st);
        if (st.state == ADVTG_LIVE_STATE_FINISHED || st.state == ADVTG_LIVE_STATE_ERROR) {
            while (advtg_live_poll_snapshot(rt, &snap) == 1) {
                if (snaps) snaps->push_back(snap);
            }
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return false;
}

}  // namespace

TEST_CASE("LiveRuntime synthetic source measures, streams waveform/level and records FLAC",
          "[phase2][live]") {
    TempDir tmp("synth_measure");
    const fs::path rec_path = tmp.path / "session.flac";
    const std::string rec_str = rec_path.string();

    advtg_live_config cfg{};
    advtg_live_config_default(&cfg, 48000.0, 28800.0);
    cfg.mode = ADVTG_LIVE_MODE_MEASURE;
    cfg.source = ADVTG_LIVE_SOURCE_SYNTHETIC;
    cfg.analysis_period_s = 0.15;
    cfg.replay_speed = 10.0;
    cfg.session.lift_angle_deg = 52.0;
    cfg.session.live_clock = 0;  // accelerated replay: do not fit host clock
    cfg.synth.bph = 28800.0;
    cfg.synth.rate_s_per_day = 6.0;
    cfg.synth.beat_error_ms = 0.5;
    cfg.synth.amplitude_deg = 270.0;
    cfg.synth.lift_angle_deg = 52.0;
    cfg.synth.snr_db = 35.0;
    cfg.synth.sample_rate = 48000;
    cfg.synth.seconds = 16.0;
    cfg.synth.seed = 42;

    advtg_audio_tag tags[] = {
        {"ADV_TG_DEVICE", "Synthetic Test"},
        {"ADV_TG_BPH", "28800"},
    };
    cfg.record_path = rec_str.c_str();
    cfg.record_tags = tags;
    cfg.n_record_tags = 2;

    advtg_live_runtime* rt = advtg_live_create(&cfg);
    REQUIRE(rt != nullptr);
    REQUIRE(advtg_live_start(rt) == ADVTG_OK);

    std::vector<advtg_snapshot> snaps;
    bool saw_full_wave = false;
    bool saw_level = false;
    bool saw_snap_wave = false;
    bool saw_snap_tape = false;
    auto drain_snaps = [&]() {
        advtg_snapshot snap{};
        while (advtg_live_poll_snapshot(rt, &snap) == 1) {
            snaps.push_back(snap);
            if (advtg_live_snapshot_waveform(rt, nullptr, 0) > 0) saw_snap_wave = true;
            if (advtg_live_snapshot_tape(rt, nullptr, nullptr, nullptr, 0) > 0) {
                saw_snap_tape = true;
            }
        }
    };
    std::vector<double> w_t(2 * 960), w_v(2 * 960);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    advtg_live_status st{};
    while (std::chrono::steady_clock::now() < deadline) {
        drain_snaps();
        const std::int64_t wn = advtg_live_read_waveform(rt, w_t.data(), w_v.data(),
                                                         static_cast<std::int64_t>(w_t.size()));
        if (wn == 2 * 960 && std::fabs(w_t.back() - 600.0) < 10.0) {
            saw_full_wave = true;
            CHECK(w_t.front() == 0.0);
        }
        advtg_live_level lvl{};
        if (advtg_live_read_level(rt, &lvl) == ADVTG_OK && lvl.valid) {
            saw_level = true;
            CHECK(std::isfinite(lvl.peak_dbfs));
            CHECK(lvl.saturated == 0);
        }
        advtg_live_status_get(rt, &st);
        if (st.state == ADVTG_LIVE_STATE_FINISHED || st.state == ADVTG_LIVE_STATE_ERROR) {
            drain_snaps();
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    advtg_live_status_get(rt, &st);
    INFO("error=" << st.error);
    CHECK(st.state == ADVTG_LIVE_STATE_FINISHED);
    CHECK(st.exhausted == 1);
    CHECK(saw_full_wave);
    CHECK(saw_level);
    REQUIRE(snaps.size() >= 4);

    const advtg_snapshot& last = snaps.back();
    CHECK(last.locked == 1);
    CHECK(last.detection_ratio > 0.95);
    CHECK(std::fabs(last.display.rate_s_per_day - 6.0) < 0.6);
    CHECK(std::fabs(last.display.beat_error_ms - 0.5) < 0.08);
    CHECK(std::fabs(last.display.amplitude_deg - 270.0) < 12.0);
    CHECK(saw_snap_wave);
    CHECK(saw_snap_tape);

    REQUIRE(advtg_live_stop(rt) == ADVTG_OK);
    advtg_live_status_get(rt, &st);
    CHECK(st.recorded_frames > 48000 * 14);
    advtg_live_destroy(rt);

    REQUIRE(fs::exists(rec_path));
    advtg_audio_file_info finfo{};
    REQUIRE(advtg_audio_info(rec_str.c_str(), &finfo) == ADVTG_OK);
    CHECK(finfo.sample_rate == 48000);
    CHECK(std::string(finfo.subtype) == "PCM_24");
    std::map<std::string, std::string> got_tags;
    REQUIRE(advtg_audio_read_tags(rec_str.c_str(), collect_tag_cb, &got_tags) == ADVTG_OK);
    CHECK(got_tags["ADV_TG_DEVICE"] == "Synthetic Test");
    CHECK(got_tags["ADV_TG_BPH"] == "28800");
}

TEST_CASE("LiveRuntime file replay on real watch recording and sample-rate mismatch",
          "[phase2][live][file]") {
    const fs::path sample = kRoot / "docs" / "samples" / "nh34.flac";
    if (!fs::exists(sample)) SKIP("missing nh34.flac");
    const std::string sample_str = sample.string();

    SECTION("replays nh34.flac and locks onto watch") {
        advtg_live_config cfg{};
        advtg_live_config_default(&cfg, 48000.0, 21600.0);
        cfg.mode = ADVTG_LIVE_MODE_MEASURE;
        cfg.source = ADVTG_LIVE_SOURCE_FILE;
        cfg.replay_path = sample_str.c_str();
        cfg.replay_speed = 15.0;
        cfg.analysis_period_s = 0.2;
        cfg.session.lift_angle_deg = 53.0;
        cfg.session.live_clock = 0;

        advtg_live_runtime* rt = advtg_live_create(&cfg);
        REQUIRE(rt != nullptr);
        REQUIRE(advtg_live_start(rt) == ADVTG_OK);
        std::vector<advtg_snapshot> snaps;
        REQUIRE(wait_finished(rt, &snaps, 20000));
        advtg_live_status st{};
        advtg_live_status_get(rt, &st);
        INFO("error=" << st.error);
        CHECK(st.state == ADVTG_LIVE_STATE_FINISHED);
        CHECK(st.exhausted == 1);
        REQUIRE(!snaps.empty());
        CHECK(snaps.back().locked == 1);
        CHECK(std::isfinite(snaps.back().display.rate_s_per_day));
        CHECK(std::isfinite(snaps.back().display.amplitude_deg));
        advtg_live_destroy(rt);
    }

    SECTION("reports sample-rate mismatch cleanly") {
        advtg_live_config cfg{};
        advtg_live_config_default(&cfg, 96000.0, 21600.0);
        cfg.mode = ADVTG_LIVE_MODE_MEASURE;
        cfg.source = ADVTG_LIVE_SOURCE_FILE;
        cfg.replay_path = sample_str.c_str();
        advtg_live_runtime* rt = advtg_live_create(&cfg);
        REQUIRE(rt != nullptr);
        REQUIRE(advtg_live_start(rt) == ADVTG_OK);
        REQUIRE(wait_finished(rt, nullptr, 10000));
        advtg_live_status st{};
        advtg_live_status_get(rt, &st);
        CHECK(st.state == ADVTG_LIVE_STATE_ERROR);
        CHECK(std::string(st.error).find("48000 Hz") != std::string::npos);
        advtg_live_destroy(rt);
    }
}

TEST_CASE("LiveRuntime PPS calibration mode via external stream", "[phase2][live][pps]") {
    constexpr int kFs = 48000;
    constexpr double kTruePpm = 15.0;
    constexpr double kPeriodSamples = kFs * (1.0 + kTruePpm * 1e-6);
    constexpr int kSeconds = 14;

    std::vector<float> sig(static_cast<std::size_t>(kFs * kSeconds), 0.0f);
    // Realistic noise floor + continuous-time buzzer bursts preserving sub-sample phase.
    std::uint64_t rng = 0x9E3779B97F4A7C15ULL;
    auto next_u = [&]() -> double {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return static_cast<double>((rng * 0x2545F4914F6CDD1DULL) >> 11) * (1.0 / 9007199254740992.0);
    };
    constexpr double kTwoPi = 6.28318530717958647692;
    for (std::size_t i = 0; i + 1 < sig.size(); i += 2) {
        const double u1 = std::max(1e-12, next_u());
        const double u2 = next_u();
        const double r = 1e-3 * std::sqrt(-2.0 * std::log(u1));
        sig[i] = static_cast<float>(r * std::cos(kTwoPi * u2));
        sig[i + 1] = static_cast<float>(r * std::sin(kTwoPi * u2));
    }
    for (int k = 0; k < kSeconds; ++k) {
        const double t_pulse = 0.25 * kFs + k * kPeriodSamples;
        const auto i0 = static_cast<std::size_t>(std::floor(t_pulse));
        for (std::size_t j = 0; j < 400 && (i0 + j) < sig.size(); ++j) {
            const double dt = std::max(0.0, static_cast<double>(i0 + j) - t_pulse);
            sig[i0 + j] += static_cast<float>(
                0.5 * std::min(dt / 4.0, 1.0) * std::exp(-dt / 80.0) *
                std::sin(kTwoPi * 2700.0 * dt / static_cast<double>(kFs)));
        }
    }

    advtg_live_config cfg{};
    advtg_live_config_default(&cfg, static_cast<double>(kFs), 28800.0);
    cfg.mode = ADVTG_LIVE_MODE_PPS;
    cfg.source = ADVTG_LIVE_SOURCE_EXTERNAL;
    cfg.buffer_s = 15.0;

    advtg_live_runtime* rt = advtg_live_create(&cfg);
    REQUIRE(rt != nullptr);
    REQUIRE(advtg_live_start(rt) == ADVTG_OK);

    // Wait for worker thread to reach RUNNING state.
    advtg_live_status st{};
    for (int i = 0; i < 100; ++i) {
        advtg_live_status_get(rt, &st);
        if (st.state == ADVTG_LIVE_STATE_RUNNING) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(st.state == ADVTG_LIVE_STATE_RUNNING);

    void* stream = advtg_live_stream(rt);
    REQUIRE(stream != nullptr);
    const std::size_t blk = 4096;
    for (std::size_t off = 0; off < sig.size(); off += blk) {
        const std::size_t n = std::min(blk, sig.size() - off);
        advtg_stream_write_f32(stream, sig.data() + off, n, 0, 0, 0, 0);
    }
    advtg_live_external_finish(rt, 1, nullptr);
    REQUIRE(wait_finished(rt, nullptr, 10000));

    advtg_pps_estimate est{};
    const int polled = advtg_live_poll_pps(rt, &est);
    CHECK(polled == 1);
    CHECK(est.valid == 1);
    CHECK(est.pulses >= 10);
    CHECK(std::fabs(est.drift.ppm - kTruePpm) < 0.3);
    const std::int64_t nr = advtg_live_pps_residuals(rt, nullptr, nullptr, 0);
    CHECK(nr >= 10);
    advtg_live_destroy(rt);
}

TEST_CASE("LiveRuntime capture-only mode detects saturation and emits no snapshots",
          "[phase2][live][capture]") {
    advtg_live_config cfg{};
    advtg_live_config_default(&cfg, 48000.0, 28800.0);
    cfg.mode = ADVTG_LIVE_MODE_CAPTURE_ONLY;
    cfg.source = ADVTG_LIVE_SOURCE_EXTERNAL;

    advtg_live_runtime* rt = advtg_live_create(&cfg);
    REQUIRE(rt != nullptr);
    REQUIRE(advtg_live_start(rt) == ADVTG_OK);

    std::vector<float> hot(4096, 0.99f);
    advtg_stream_write_f32(advtg_live_stream(rt), hot.data(), hot.size(), 0, 0, 0, 0);

    advtg_live_level lvl{};
    REQUIRE(advtg_live_read_level(rt, &lvl) == ADVTG_OK);
    CHECK(lvl.valid == 1);
    CHECK(lvl.saturated == 1);
    CHECK(lvl.peak_dbfs >= -1.0);

    advtg_snapshot snap{};
    CHECK(advtg_live_poll_snapshot(rt, &snap) == 0);

    REQUIRE(advtg_live_stop(rt) == ADVTG_OK);
    advtg_live_destroy(rt);
}
