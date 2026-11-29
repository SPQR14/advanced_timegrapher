// Single-process multi-threaded C++20 live runtime (Phase 2 of docs/PLAN_MIGRACION_CPP.md).
//
// Replaces the Python child processes (capture_process, process_capture, analysis_process) and
// FileReplay with one native runtime:
//   - capture / replay / synthetic / external producer -> lock-free SPSC NativeSampleStream
//   - background analysis thread -> MeasurementSession::update (4-8 Hz) or GPS PPS calibrator,
//     plus optional atomic 24-bit FLAC session recording
//   - bounded snapshot ring with double-buffered consumer slot -> consumed from one GUI thread
//     with zero serialization (no pickle, no pipes, no GIL contention)
//   - smooth-scrolling live waveform (C++ Playout + minmax_decimate_f32) and input level meter.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "advtg.h"
#include "advtg_bits.hpp"
#include "advtg_runtime.hpp"
#include "advtg_session.hpp"

#ifndef ADVTG_WITH_AUDIO_CAPTURE
#  define ADVTG_WITH_AUDIO_CAPTURE 1
#endif
#ifndef ADVTG_WITH_AUDIO_IO
#  define ADVTG_WITH_AUDIO_IO 1
#endif

namespace advtg::live {
namespace {

inline constexpr double kSampleRateTol = 1e-6;
inline constexpr double kPlayoutSafetyS = 0.008;
inline constexpr double kPlayoutTrackS = 1.0;
inline constexpr double kPlayoutGainPerS = 0.5;
inline constexpr double kPlayoutResyncS = 0.5;
inline constexpr double kPlayoutStartS = 0.05;
inline constexpr double kSaturationDbfs = -1.0;
inline constexpr double kPpsEmitPeriodS = 0.5;
inline constexpr double kRecordTickS = 0.06;
inline constexpr std::size_t kSnapshotQueueCap = 8;

inline double dbfs(double v) noexcept {
    return (v > 0.0) ? (20.0 * std::log10(v)) : -std::numeric_limits<double>::infinity();
}

inline std::string basename_of(const std::string& p) {
    const auto pos = p.find_last_of("/\\");
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

std::string join_lines(const std::vector<std::string>& lines) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i) out.push_back('\n');
        out += lines[i];
    }
    return out;
}

std::int32_t copy_str(const std::string& s, char* buf, std::int32_t cap) noexcept {
    if (buf && cap > 0) {
        const std::size_t n = std::min<std::size_t>(s.size(), static_cast<std::size_t>(cap - 1));
        if (n) std::memcpy(buf, s.data(), n);
        buf[n] = '\0';
    }
    return static_cast<std::int32_t>(s.size());
}

// Exact C++ counterpart of adv_tg.ui.capture_worker._Playout (display-only smooth scroll).
class Playout {
public:
    explicit Playout(double fs) : fs_(fs) {}

    void reset() noexcept {
        has_pos_ = false;
        pos_ = 0.0;
        t_ = 0.0;
        margins_.clear();
    }

    std::int64_t advance(double now_s, std::int64_t total) {
        const double tot = static_cast<double>(total);
        if (!has_pos_) {
            pos_ = std::max(0.0, tot - kPlayoutStartS * fs_);
            t_ = now_s;
            has_pos_ = true;
            return static_cast<std::int64_t>(pos_);
        }
        const double dt = std::max(0.0, now_s - t_);
        t_ = now_s;
        double pos = pos_ + fs_ * dt;
        double margin = tot - pos;
        if (margin < 0.0 || margin > kPlayoutResyncS * fs_) {
            pos = (margin < 0.0) ? tot : (tot - kPlayoutSafetyS * fs_);
            margin = tot - pos;
            margins_.clear();
        }
        margins_.emplace_back(now_s, margin);
        while (!margins_.empty() && margins_.front().first < now_s - kPlayoutTrackS) {
            margins_.pop_front();
        }
        double lowest = margins_.front().second;
        for (const auto& kv : margins_) {
            if (kv.second < lowest) lowest = kv.second;
        }
        const double step = kPlayoutGainPerS * dt * (lowest - kPlayoutSafetyS * fs_);
        pos = std::min(pos + step, tot);
        if (step != 0.0) {
            for (auto& kv : margins_) kv.second -= step;
        }
        pos_ = pos;
        return static_cast<std::int64_t>(pos_);
    }

private:
    double fs_ = 48000.0;
    bool has_pos_ = false;
    double pos_ = 0.0;
    double t_ = 0.0;
    std::deque<std::pair<double, double>> margins_;
};

struct SnapshotSlot {
    advtg_snapshot snap{};
    std::vector<double> waveform;
    std::vector<double> tape_t;
    std::vector<double> tape_off_ms;
    std::vector<std::int8_t> tape_par;
    std::vector<advtg_window_rate> windows;
    std::string metric_warnings;
    std::string detector_warnings;
    std::vector<advtg_warning> metric_warning_codes;
    std::vector<advtg_warning> detector_warning_codes;
    bool valid = false;
};

struct PpsSlot {
    advtg_pps_estimate est{};
    std::vector<double> t_s;
    std::vector<double> residual_us;
    bool valid = false;
};

}  // namespace

class LiveRuntime {
public:
    explicit LiveRuntime(const advtg_live_config& cfg)
        : cfg_(cfg),
          fs_(cfg.session.sample_rate),
          playout_(cfg.session.sample_rate) {
        if (!(fs_ >= 8000.0) || !std::isfinite(fs_)) {
            throw std::invalid_argument("sample_rate must be >= 8000 Hz");
        }
        if (cfg_.mode < ADVTG_LIVE_MODE_CAPTURE_ONLY || cfg_.mode > ADVTG_LIVE_MODE_PPS) {
            throw std::invalid_argument("invalid live runtime mode");
        }
        if (cfg_.source < ADVTG_LIVE_SOURCE_DEVICE || cfg_.source > ADVTG_LIVE_SOURCE_EXTERNAL) {
            throw std::invalid_argument("invalid live runtime source");
        }
        if (cfg_.buffer_s <= 0.0 || !std::isfinite(cfg_.buffer_s)) cfg_.buffer_s = 10.0;
        if (cfg_.analysis_period_s <= 0.0 || !std::isfinite(cfg_.analysis_period_s)) {
            cfg_.analysis_period_s = 0.25;
        }
        if (cfg_.waveform_window_s <= 0.0 || !std::isfinite(cfg_.waveform_window_s)) {
            cfg_.waveform_window_s = 0.6;
        }
        if (cfg_.waveform_bins <= 0) cfg_.waveform_bins = 960;
        if (cfg_.blocksize < 0) cfg_.blocksize = 1024;
        if (cfg_.replay_speed <= 0.0 || !std::isfinite(cfg_.replay_speed)) {
            cfg_.replay_speed = 1.0;
        }
        if (cfg_.pps_threshold_sigma <= 0.0 || !std::isfinite(cfg_.pps_threshold_sigma)) {
            cfg_.pps_threshold_sigma = 8.0;
        }
        if (cfg_.pps_nominal_period_s <= 0.0 || !std::isfinite(cfg_.pps_nominal_period_s)) {
            cfg_.pps_nominal_period_s = 1.0;
        }
        if (cfg_.pps_reference_sigma_ppm <= 0.0 || !std::isfinite(cfg_.pps_reference_sigma_ppm)) {
            cfg_.pps_reference_sigma_ppm = 0.05;
        }

        if (cfg.pa_lib_path && *cfg.pa_lib_path) pa_lib_path_ = cfg.pa_lib_path;
        if (cfg.replay_path && *cfg.replay_path) replay_path_ = cfg.replay_path;
        if (cfg.record_path && *cfg.record_path) record_path_ = cfg.record_path;
        if (cfg.record_tags && cfg.n_record_tags > 0) {
            record_tags_.reserve(cfg.n_record_tags);
            for (std::size_t i = 0; i < cfg.n_record_tags; ++i) {
                const auto& t = cfg.record_tags[i];
                if (t.key && *t.key && t.value) {
                    record_tags_.emplace_back(t.key, t.value);
                }
            }
        }
        // Clear dangling caller pointers inside stored copy of cfg_.
        cfg_.pa_lib_path = nullptr;
        cfg_.replay_path = nullptr;
        cfg_.record_path = nullptr;
        cfg_.record_tags = nullptr;
        cfg_.n_record_tags = 0;

        const std::size_t cap = std::max<std::size_t>(
            4096, static_cast<std::size_t>(std::llround(fs_ * cfg_.buffer_s)));
        stream_ = std::make_unique<runtime::NativeSampleStream>(cap, fs_, 8192, cfg_.perf_offset_ns);

        // Validate session config eagerly in MEASURE mode so bad BPH/params fail at create().
        if (cfg_.mode == ADVTG_LIVE_MODE_MEASURE) {
            session_ = std::make_unique<session::MeasurementSession>(cfg_.session, stream_.get());
        } else if (cfg_.mode == ADVTG_LIVE_MODE_PPS) {
            pps_det_ = advtg_pps_detector_create(fs_, cfg_.pps_threshold_sigma);
            pps_cal_ = advtg_pps_calibrator_create(fs_, cfg_.pps_nominal_period_s,
                                                   cfg_.pps_reference_sigma_ppm);
            if (!pps_det_ || !pps_cal_) {
                if (pps_det_) advtg_pps_detector_destroy(pps_det_);
                if (pps_cal_) advtg_pps_calibrator_destroy(pps_cal_);
                throw std::runtime_error("failed to initialize PPS detector/calibrator");
            }
        }

        // Pre-allocate scratch buffers for consumer and worker hot paths.
        const std::size_t wave_n = std::max<std::size_t>(
            4096, static_cast<std::size_t>(std::llround(cfg_.waveform_window_s * fs_)) + 1024);
        wave_scratch_.reserve(wave_n);
        level_scratch_.reserve(static_cast<std::size_t>(fs_ * 0.5));
        rec_scratch_.reserve(static_cast<std::size_t>(fs_ * 0.5));
        pps_scratch_.reserve(static_cast<std::size_t>(fs_ * 0.5));

        snap_ring_.resize(kSnapshotQueueCap);
    }

    ~LiveRuntime() {
        stop();
        if (pps_det_) {
            advtg_pps_detector_destroy(pps_det_);
            pps_det_ = nullptr;
        }
        if (pps_cal_) {
            advtg_pps_calibrator_destroy(pps_cal_);
            pps_cal_ = nullptr;
        }
    }

    LiveRuntime(const LiveRuntime&) = delete;
    LiveRuntime& operator=(const LiveRuntime&) = delete;

    runtime::NativeSampleStream* stream() noexcept { return stream_.get(); }

    int start() {
        int expected = ADVTG_LIVE_STATE_IDLE;
        if (!state_.compare_exchange_strong(expected, ADVTG_LIVE_STATE_STARTING,
                                            std::memory_order_acq_rel)) {
            if (expected == ADVTG_LIVE_STATE_STARTING || expected == ADVTG_LIVE_STATE_RUNNING) {
                return ADVTG_OK;
            }
            set_error("LiveRuntime ya fue ejecutado; crea una nueva instancia");
            return ADVTG_ERR_INVALID;
        }
        stop_req_.store(false, std::memory_order_release);
        source_exhausted_.store(false, std::memory_order_release);
        external_done_.store(false, std::memory_order_release);
        playout_.reset();
        last_level_idx_ = 0;

        worker_thread_ = std::thread(&LiveRuntime::worker_main, this);
        return ADVTG_OK;
    }

    int stop() {
        stop_req_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(wake_mu_);
            wake_cv_.notify_all();
        }
        {
            std::lock_guard<std::mutex> lk(prod_mu_);
            prod_cv_.notify_all();
        }
        if (worker_thread_.joinable()) {
            worker_thread_.join();
        }
        if (producer_thread_.joinable()) {
            producer_thread_.join();
        }
        return ADVTG_OK;
    }

    void external_finish(bool exhausted, const char* error_msg) {
        if (!exhausted && error_msg && *error_msg) {
            set_error(error_msg);
        }
        external_exhausted_.store(exhausted, std::memory_order_release);
        external_done_.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lk(wake_mu_);
        wake_cv_.notify_all();
    }

    void status_get(advtg_live_status* out) const noexcept {
        if (!out) return;
        std::memset(out, 0, sizeof *out);
        const int st = state_.load(std::memory_order_acquire);
        out->state = st;
        out->active = (st == ADVTG_LIVE_STATE_STARTING || st == ADVTG_LIVE_STATE_RUNNING) ? 1 : 0;
        out->exhausted = exhausted_.load(std::memory_order_acquire) ? 1 : 0;
        out->open_blocksize = open_blocksize_.load(std::memory_order_acquire);
        out->open_high_latency = open_high_latency_.load(std::memory_order_acquire);
        out->channels = channels_.load(std::memory_order_acquire);
        out->actual_sample_rate = actual_fs_.load(std::memory_order_acquire);

        runtime::NativeStreamStats ss{};
        stream_->stats(&ss);
        out->ingest_ratio = ss.ingest_ratio;
        out->total_samples = ss.total_samples;
        out->stream_blocks = ss.blocks;

        {
            std::lock_guard<std::mutex> lk(cap_mu_);
#if ADVTG_WITH_AUDIO_CAPTURE
            if (cap_) {
                runtime::NativeCaptureStats cs{};
                cap_->stats(&cs);
                out->status_flags = cs.status_flags;
                out->callbacks = cs.callbacks;
                out->callback_errors = cs.callback_errors;
                out->max_callback_us = cs.max_callback_us;
            } else
#endif
            {
                out->status_flags = prod_status_flags_.load(std::memory_order_relaxed);
                out->callbacks = prod_callbacks_.load(std::memory_order_relaxed);
                out->callback_errors = prod_callback_errors_.load(std::memory_order_relaxed);
                out->max_callback_us =
                    static_cast<double>(prod_max_cb_ns_.load(std::memory_order_relaxed)) / 1e3;
            }
        }

        out->snapshot_seq = snapshot_seq_.load(std::memory_order_acquire);
        out->updates = updates_.load(std::memory_order_acquire);
        out->snapshots_dropped = snapshots_dropped_.load(std::memory_order_acquire);
        out->max_analysis_ms =
            static_cast<double>(max_analysis_ns_.load(std::memory_order_relaxed)) / 1e6;
        out->recorded_frames = recorded_frames_.load(std::memory_order_acquire);
        out->recorded_lost = recorded_lost_.load(std::memory_order_acquire);
        out->pps_lost_samples = pps_lost_.load(std::memory_order_acquire);
        out->has_pps = (pps_seq_.load(std::memory_order_acquire) > 0) ? 1 : 0;

        std::lock_guard<std::mutex> lk(err_mu_);
        copy_str(error_, out->error, static_cast<std::int32_t>(sizeof out->error));
    }

    int poll_snapshot(advtg_snapshot* out) {
        std::lock_guard<std::mutex> lk(snap_mu_);
        if (snap_count_ == 0) return 0;
        // Swap pre-allocated vectors into consumer_slot_ without heap churn.
        std::swap(consumer_slot_, snap_ring_[snap_head_]);
        snap_ring_[snap_head_].valid = false;
        snap_head_ = (snap_head_ + 1) % snap_ring_.size();
        --snap_count_;
        if (out) *out = consumer_slot_.snap;
        return 1;
    }

    const SnapshotSlot& consumer_slot() const noexcept { return consumer_slot_; }

    int poll_pps(advtg_pps_estimate* out) {
        const std::uint64_t seq = pps_seq_.load(std::memory_order_acquire);
        if (seq == 0) return 0;
        const bool is_new = (seq != consumer_pps_seq_);
        if (is_new || !consumer_pps_.valid) {
            std::lock_guard<std::mutex> lk(pps_mu_);
            consumer_pps_ = latest_pps_;
            consumer_pps_seq_ = seq;
        }
        if (out) *out = consumer_pps_.est;
        return is_new ? 1 : 0;
    }

    const PpsSlot& consumer_pps() const noexcept { return consumer_pps_; }

    std::int64_t read_waveform(double* time_ms, double* values, std::int64_t cap) {
        const std::size_t bins = static_cast<std::size_t>(cfg_.waveform_bins);
        const std::size_t n_win = std::max<std::size_t>(
            1, static_cast<std::size_t>(std::llround(cfg_.waveform_window_s * fs_)));
        const std::size_t size = n_win / bins;
        const std::int64_t total = stream_->total_samples();
        if (total <= 0) return 0;

        const double now_s = static_cast<double>(runtime::steady_now_ns()) * 1e-9;
        std::int64_t end = playout_.advance(now_s, total);
        std::size_t got = 0;

        if (size >= 2) {
            const std::int64_t sz = static_cast<std::int64_t>(size);
            end -= (end % sz);
            const std::int64_t start = end - sz * static_cast<std::int64_t>(bins);
            if (start >= stream_->oldest_available() && end > start) {
                const std::size_t want = static_cast<std::size_t>(end - start);
                wave_scratch_.resize(want);
                if (stream_->read_f32(start, end, wave_scratch_.data()) == 0) {
                    got = want;
                }
            }
        }
        if (got == 0) {
            // Young stream, tiny window, or reader lapped: read latest up to n_win.
            const std::int64_t tot2 = stream_->total_samples();
            const std::int64_t oldest = stream_->oldest_available();
            const std::int64_t start = std::max(oldest, tot2 - static_cast<std::int64_t>(n_win));
            if (tot2 <= start) return 0;
            std::size_t want = static_cast<std::size_t>(tot2 - start);
            wave_scratch_.resize(want);
            if (stream_->read_f32(start, tot2, wave_scratch_.data()) != 0) return 0;
            got = want;
            if (got > 2 * bins) {
                const std::size_t rem = got % bins;
                if (rem > 0) {
                    std::memmove(wave_scratch_.data(), wave_scratch_.data() + rem,
                                 (got - rem) * sizeof(float));
                    got -= rem;
                }
            }
        }
        if (got == 0) return 0;

        if (got <= 2 * bins) {
            const std::int64_t out_n = static_cast<std::int64_t>(got);
            const std::int64_t m = std::min(out_n, std::max<std::int64_t>(0, cap));
            const double scale = 1000.0 / fs_;
            for (std::int64_t i = 0; i < m; ++i) {
                if (time_ms) time_ms[i] = static_cast<double>(i) * scale;
                if (values) values[i] = static_cast<double>(wave_scratch_[static_cast<std::size_t>(i)]);
            }
            return out_n;
        }

        const std::size_t bin_size = got / bins;
        const std::size_t n_trimmed = bin_size * bins;
        const std::int64_t out_n = static_cast<std::int64_t>(2 * bins);
        if (cap >= out_n) {
            if (values) {
                runtime::minmax_decimate_f32(wave_scratch_.data(), n_trimmed, bins, values);
            }
            if (time_ms) {
                const double t_end = static_cast<double>(n_trimmed) / fs_ * 1000.0;
                const double denom = static_cast<double>(out_n - 1);
                for (std::int64_t i = 0; i < out_n; ++i) {
                    time_ms[i] = t_end * (static_cast<double>(i) / denom);
                }
            }
        }
        return out_n;
    }

    int read_level(advtg_live_level* out) {
        if (!out) return ADVTG_ERR_INVALID;
        out->peak_dbfs = -std::numeric_limits<double>::infinity();
        out->rms_dbfs = -std::numeric_limits<double>::infinity();
        out->saturated = 0;
        out->valid = 0;

        const std::int64_t total = stream_->total_samples();
        const std::int64_t start = std::max(last_level_idx_, stream_->oldest_available());
        if (total <= start) return ADVTG_OK;
        const std::size_t n = static_cast<std::size_t>(total - start);
        level_scratch_.resize(n);
        if (stream_->read_f32(start, total, level_scratch_.data()) != 0) {
            last_level_idx_ = total;
            return ADVTG_OK;
        }
        last_level_idx_ = total;
        if (n == 0) return ADVTG_OK;

        double peak = 0.0;
        double sumsq = 0.0;
        const float* p = level_scratch_.data();
        for (std::size_t i = 0; i < n; ++i) {
            const double v = static_cast<double>(p[i]);
            const double av = std::fabs(v);
            if (av > peak) peak = av;
            sumsq += v * v;
        }
        const double peak_db = dbfs(peak);
        const double rms_db = dbfs(std::sqrt(sumsq / static_cast<double>(n)));
        out->peak_dbfs = peak_db;
        out->rms_dbfs = rms_db;
        out->saturated = (peak_db >= kSaturationDbfs) ? 1 : 0;
        out->valid = 1;
        return ADVTG_OK;
    }

    std::string last_error_copy() const {
        std::lock_guard<std::mutex> lk(err_mu_);
        return error_;
    }

private:
    void set_error(const std::string& msg) {
        std::lock_guard<std::mutex> lk(err_mu_);
        error_ = msg;
    }

    bool open_source() {
        if (cfg_.source == ADVTG_LIVE_SOURCE_EXTERNAL) {
            actual_fs_.store(fs_, std::memory_order_release);
            channels_.store(1, std::memory_order_release);
            open_blocksize_.store(cfg_.blocksize > 0 ? cfg_.blocksize : 1024,
                                  std::memory_order_release);
            open_high_latency_.store(cfg_.high_latency ? 1 : 0, std::memory_order_release);
            return true;
        }

        if (cfg_.source == ADVTG_LIVE_SOURCE_DEVICE) {
#if ADVTG_WITH_AUDIO_CAPTURE
            const int primary_bs = cfg_.blocksize;
            const int primary_hl = cfg_.high_latency ? 1 : 0;
            const int attempts[2][2] = {{primary_bs, primary_hl}, {0, 1}};
            const int n_attempts = (primary_bs == 0 && primary_hl == 1) ? 1 : 2;
            std::string last_err;
            const std::string dev_label =
                (cfg_.device_id >= 0) ? std::to_string(cfg_.device_id) : "predeterminado";
            const char* hint = pa_lib_path_.empty() ? nullptr : pa_lib_path_.c_str();

            for (int a = 0; a < n_attempts; ++a) {
                const int bs = attempts[a][0];
                const int hl = attempts[a][1];
                auto cap = std::make_unique<runtime::NativeAudioCapture>(
                    stream_.get(), cfg_.device_id, fs_, static_cast<std::size_t>(bs), hl);
                const int rc_open = cap->open(hint, 0);
                if (rc_open == -2) {
                    set_error("No se pudo cargar PortAudio (" + std::string(cap->last_error()) +
                              "). Instala PortAudio para capturar audio.");
                    return false;
                }
                if (rc_open != 0) {
                    last_err = cap->last_error();
                    cap->close();
                    continue;
                }
                runtime::NativeCaptureStats st{};
                cap->stats(&st);
                const double actual = st.actual_sample_rate;
                if (actual > 0.0 && std::fabs(actual - fs_) > kSampleRateTol * fs_) {
                    cap->close();
                    char buf[256];
                    std::snprintf(
                        buf, sizeof buf,
                        "La tasa de muestreo efectiva del dispositivo %s (%.1f Hz) no coincide con "
                        "la pedida (%.0f Hz).",
                        dev_label.c_str(), actual, fs_);
                    set_error(buf);
                    return false;
                }
                const int rc_start = cap->start();
                if (rc_start < 0) {
                    last_err = cap->last_error();
                    cap->close();
                    continue;
                }
                open_blocksize_.store(bs, std::memory_order_release);
                open_high_latency_.store(hl, std::memory_order_release);
                channels_.store(st.channels, std::memory_order_release);
                actual_fs_.store(actual > 0.0 ? actual : fs_, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lk(cap_mu_);
                    cap_ = std::move(cap);
                }
                return true;
            }
            char buf[256];
            std::snprintf(buf, sizeof buf,
                          "No se pudo abrir el dispositivo de audio %s a %.0f Hz: %s",
                          dev_label.c_str(), fs_, last_err.c_str());
            set_error(buf);
            return false;
#else
            set_error("Captura PortAudio desactivada en esta compilación");
            return false;
#endif
        }

        if (cfg_.source == ADVTG_LIVE_SOURCE_FILE) {
#if ADVTG_WITH_AUDIO_IO
            if (replay_path_.empty()) {
                set_error("replay_path vacío");
                return false;
            }
            advtg_audio_file_info info{};
            if (advtg_audio_info(replay_path_.c_str(), &info) != ADVTG_OK) {
                const char* ae = advtg_audio_last_error();
                set_error(std::string("No se pudo abrir el archivo de repetición: ") +
                          (ae ? ae : replay_path_));
                return false;
            }
            const int want_fs = static_cast<int>(std::llround(fs_));
            if (info.sample_rate != want_fs) {
                char buf[256];
                std::snprintf(buf, sizeof buf,
                              "el archivo '%s' está a %d Hz; elige esa frecuencia de muestreo",
                              basename_of(replay_path_).c_str(), info.sample_rate);
                set_error(buf);
                return false;
            }
            std::vector<double> tmp_f64(static_cast<std::size_t>(info.frames));
            if (advtg_audio_read_mono(replay_path_.c_str(), -1, 0, tmp_f64.data(), tmp_f64.size(),
                                      &info) != ADVTG_OK) {
                const char* ae = advtg_audio_last_error();
                set_error(std::string("Error leyendo archivo de repetición: ") +
                          (ae ? ae : replay_path_));
                return false;
            }
            source_samples_.resize(tmp_f64.size());
            for (std::size_t i = 0; i < tmp_f64.size(); ++i) {
                source_samples_[i] = static_cast<float>(tmp_f64[i]);
            }
            actual_fs_.store(fs_, std::memory_order_release);
            channels_.store(1, std::memory_order_release);
            open_blocksize_.store(cfg_.blocksize > 0 ? cfg_.blocksize : 1024,
                                  std::memory_order_release);
            open_high_latency_.store(1, std::memory_order_release);
            producer_thread_ = std::thread(&LiveRuntime::producer_main, this);
            return true;
#else
            set_error("E/S de archivos de audio desactivada en esta compilación");
            return false;
#endif
        }

        if (cfg_.source == ADVTG_LIVE_SOURCE_SYNTHETIC) {
            advtg_synth_config sc = cfg_.synth;
            if (sc.sample_rate <= 0) sc.sample_rate = static_cast<std::int32_t>(std::llround(fs_));
            if (sc.bph <= 0.0) sc.bph = cfg_.session.bph;
            if (sc.seconds <= 0.0) sc.seconds = 30.0;
            const std::int64_t n =
                static_cast<std::int64_t>(std::llrint(sc.seconds * static_cast<double>(sc.sample_rate)));
            if (n <= 0) {
                set_error("No se pudo generar la señal sintética");
                return false;
            }
            std::vector<double> tmp_f64(static_cast<std::size_t>(n));
            if (advtg_synth_watch(&sc, tmp_f64.data(), tmp_f64.size()) != n) {
                set_error("Error generando la señal sintética");
                return false;
            }
            source_samples_.resize(tmp_f64.size());
            for (std::size_t i = 0; i < tmp_f64.size(); ++i) {
                source_samples_[i] = static_cast<float>(tmp_f64[i]);
            }
            actual_fs_.store(fs_, std::memory_order_release);
            channels_.store(1, std::memory_order_release);
            open_blocksize_.store(cfg_.blocksize > 0 ? cfg_.blocksize : 1024,
                                  std::memory_order_release);
            open_high_latency_.store(1, std::memory_order_release);
            producer_thread_ = std::thread(&LiveRuntime::producer_main, this);
            return true;
        }

        return false;
    }

    void close_source() {
        {
            std::lock_guard<std::mutex> lk(prod_mu_);
            prod_stop_ = true;
            prod_cv_.notify_all();
        }
        if (producer_thread_.joinable()) {
            producer_thread_.join();
        }
#if ADVTG_WITH_AUDIO_CAPTURE
        std::unique_ptr<runtime::NativeAudioCapture> cap;
        {
            std::lock_guard<std::mutex> lk(cap_mu_);
            cap = std::move(cap_);
        }
        if (cap) {
            runtime::NativeCaptureStats cs{};
            cap->stats(&cs);
            prod_status_flags_.store(cs.status_flags, std::memory_order_relaxed);
            prod_callbacks_.store(cs.callbacks, std::memory_order_relaxed);
            prod_callback_errors_.store(cs.callback_errors, std::memory_order_relaxed);
            prod_max_cb_ns_.store(static_cast<std::int64_t>(std::llround(cs.max_callback_us * 1e3)),
                                  std::memory_order_relaxed);
            cap->close();
        }
#endif
    }

    void producer_main() {
        const std::size_t bs = static_cast<std::size_t>(
            cfg_.blocksize > 0 ? cfg_.blocksize : 1024);
        const std::size_t n_total = source_samples_.size();
        const double speed = cfg_.replay_speed;
        const auto t0_tp = std::chrono::steady_clock::now();
        const std::int64_t t0_ns = runtime::steady_now_ns() + cfg_.perf_offset_ns;
        std::size_t pos = 0;

        while (pos < n_total && !stop_req_.load(std::memory_order_acquire)) {
            const std::size_t end = std::min(pos + bs, n_total);
            const auto rel_ns = static_cast<std::int64_t>(
                std::llround(static_cast<double>(end) / fs_ / speed * 1e9));
            const auto target_tp = t0_tp + std::chrono::nanoseconds(rel_ns);
            {
                std::unique_lock<std::mutex> lk(prod_mu_);
                if (prod_cv_.wait_until(lk, target_tp, [this] {
                        return prod_stop_ || stop_req_.load(std::memory_order_acquire);
                    })) {
                    break;
                }
            }
            const std::int64_t cb0 = runtime::steady_now_ns();
            prod_callbacks_.fetch_add(1, std::memory_order_relaxed);
            stream_->write_f32(source_samples_.data() + pos, end - pos, t0_ns + rel_ns, true, 0, 0);
            const std::int64_t dt = runtime::steady_now_ns() - cb0;
            std::int64_t cur = prod_max_cb_ns_.load(std::memory_order_relaxed);
            while (dt > cur && !prod_max_cb_ns_.compare_exchange_weak(cur, dt, std::memory_order_relaxed)) {
            }
            pos = end;
        }
        if (pos >= n_total) {
            source_exhausted_.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lk(wake_mu_);
            wake_cv_.notify_all();
        }
    }

    void open_recorder() {
#if ADVTG_WITH_AUDIO_IO
        if (cfg_.mode != ADVTG_LIVE_MODE_MEASURE || record_path_.empty()) return;
        std::vector<advtg_audio_tag> tags;
        tags.reserve(record_tags_.size());
        for (const auto& kv : record_tags_) {
            tags.push_back(advtg_audio_tag{kv.first.c_str(), kv.second.c_str()});
        }
        writer_ = advtg_audio_writer_open(
            record_path_.c_str(), static_cast<std::int32_t>(std::llround(fs_)), 1, "PCM_24",
            "adv_tg GUI", tags.empty() ? nullptr : tags.data(), tags.size());
#endif
    }

    void drain_recording() {
#if ADVTG_WITH_AUDIO_IO
        if (!writer_) return;
        const std::int64_t total = stream_->total_samples();
        const std::int64_t start = std::max(rec_idx_, stream_->oldest_available());
        if (start > rec_idx_) {
            rec_lost_ += (start - rec_idx_);
        }
        if (total <= start) return;
        const std::size_t n = static_cast<std::size_t>(total - start);
        rec_scratch_.resize(n);
        if (stream_->read_f64(start, total, rec_scratch_.data()) != 0) {
            rec_lost_ += (total - start);
            rec_idx_ = total;
            return;
        }
        std::int64_t clipped = 0;
        advtg_audio_writer_write(writer_, rec_scratch_.data(), static_cast<std::int64_t>(n), 1,
                                 &clipped);
        rec_idx_ = total;
        recorded_lost_.store(rec_lost_, std::memory_order_relaxed);
#endif
    }

    void close_recorder() {
#if ADVTG_WITH_AUDIO_IO
        if (!writer_) return;
        drain_recording();
        if (rec_lost_ > 0) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(rec_lost_));
            advtg_audio_writer_set_tag(writer_, "ADV_TG_LOST_SAMPLES", buf);
        }
        std::int64_t frames = 0;
        std::int64_t clipped = 0;
        const int discard = (rec_idx_ <= 0) ? 1 : 0;
        advtg_audio_writer_close(writer_, discard, &frames, &clipped);
        writer_ = nullptr;
        recorded_frames_.store(frames, std::memory_order_release);
        recorded_lost_.store(rec_lost_, std::memory_order_release);
#endif
    }

    void run_measure_update() {
        if (!session_) return;
        const std::int64_t t0 = runtime::steady_now_ns();
        advtg_snapshot snap{};
        session_->update(snap);
        const std::int64_t dt = runtime::steady_now_ns() - t0;
        std::int64_t cur = max_analysis_ns_.load(std::memory_order_relaxed);
        while (dt > cur && !max_analysis_ns_.compare_exchange_weak(cur, dt, std::memory_order_relaxed)) {
        }

        // Fill staging_slot_ (reusing vector capacity) before short mutex swap into ring.
        staging_slot_.snap = snap;
        staging_slot_.waveform = session_->waveform();
        staging_slot_.tape_t = session_->tape_time_s();
        staging_slot_.tape_off_ms = session_->tape_offset_ms();
        staging_slot_.tape_par = session_->tape_parity();
        staging_slot_.windows.resize(session_->metric_windows().size());
        if (!staging_slot_.windows.empty()) {
            std::memcpy(staging_slot_.windows.data(), session_->metric_windows().data(),
                        staging_slot_.windows.size() * sizeof(advtg_window_rate));
        }
        staging_slot_.metric_warnings = join_lines(session_->metric_warnings());
        staging_slot_.detector_warnings = join_lines(session_->detector_warnings());
        staging_slot_.metric_warning_codes = session_->metric_warning_codes();
        staging_slot_.detector_warning_codes = session_->detector_warning_codes();
        staging_slot_.valid = true;

        {
            std::lock_guard<std::mutex> lk(snap_mu_);
            if (snap_count_ == snap_ring_.size()) {
                snap_head_ = (snap_head_ + 1) % snap_ring_.size();
                --snap_count_;
                snapshots_dropped_.fetch_add(1, std::memory_order_relaxed);
            }
            const std::size_t tail = (snap_head_ + snap_count_) % snap_ring_.size();
            std::swap(snap_ring_[tail], staging_slot_);
            ++snap_count_;
        }
        updates_.fetch_add(1, std::memory_order_release);
        snapshot_seq_.fetch_add(1, std::memory_order_release);
    }

    void feed_pps() {
        if (!pps_det_ || !pps_cal_) return;
        const std::int64_t total = stream_->total_samples();
        const std::int64_t start = std::max(pps_idx_, stream_->oldest_available());
        if (start > pps_idx_) {
            pps_lost_local_ += (start - pps_idx_);
            pps_lost_.store(pps_lost_local_, std::memory_order_relaxed);
        }
        if (total <= start) return;
        const std::size_t n = static_cast<std::size_t>(total - start);
        pps_scratch_.resize(n);
        if (stream_->read_f64(start, total, pps_scratch_.data()) != 0) {
            pps_lost_local_ += (total - start);
            pps_lost_.store(pps_lost_local_, std::memory_order_relaxed);
            pps_idx_ = total;
            return;
        }
        const std::int64_t np = advtg_pps_detector_process(pps_det_, pps_scratch_.data(), n, start,
                                                           nullptr, 0);
        if (np > 0) {
            pps_pulses_tmp_.resize(static_cast<std::size_t>(np));
            advtg_pps_detector_last_pulses(pps_det_, pps_pulses_tmp_.data(), np);
            pps_idx_tmp_.resize(static_cast<std::size_t>(np));
            for (std::int64_t i = 0; i < np; ++i) {
                pps_idx_tmp_[static_cast<std::size_t>(i)] =
                    pps_pulses_tmp_[static_cast<std::size_t>(i)].index;
            }
            advtg_pps_calibrator_add(pps_cal_, pps_idx_tmp_.data(), pps_idx_tmp_.size());
        }
        pps_idx_ = total;
    }

    void publish_pps() {
        if (!pps_cal_) return;
        advtg_pps_estimate est{};
        if (advtg_pps_calibrator_estimate(pps_cal_, &est) != ADVTG_OK) return;
        const std::int64_t nr = advtg_pps_calibrator_residuals(pps_cal_, nullptr, nullptr, 0);
        std::vector<double> t_s, res_us;
        if (nr > 0) {
            t_s.resize(static_cast<std::size_t>(nr));
            res_us.resize(static_cast<std::size_t>(nr));
            advtg_pps_calibrator_residuals(pps_cal_, t_s.data(), res_us.data(), nr);
        }
        {
            std::lock_guard<std::mutex> lk(pps_mu_);
            latest_pps_.est = est;
            latest_pps_.t_s = std::move(t_s);
            latest_pps_.residual_us = std::move(res_us);
            latest_pps_.valid = true;
        }
        pps_seq_.fetch_add(1, std::memory_order_release);
    }

    bool device_still_active() const noexcept {
        if (cfg_.source != ADVTG_LIVE_SOURCE_DEVICE) return true;
#if ADVTG_WITH_AUDIO_CAPTURE
        std::lock_guard<std::mutex> lk(cap_mu_);
        return cap_ && cap_->is_active();
#else
        return false;
#endif
    }

    void worker_main() {
        try {
            if (!open_source()) {
                state_.store(ADVTG_LIVE_STATE_ERROR, std::memory_order_release);
                return;
            }
            if (stop_req_.load(std::memory_order_acquire)) {
                close_source();
                state_.store(ADVTG_LIVE_STATE_FINISHED, std::memory_order_release);
                return;
            }

            if (cfg_.mode == ADVTG_LIVE_MODE_PPS) {
                pps_idx_ = stream_->total_samples();
            }
            open_recorder();
            state_.store(ADVTG_LIVE_STATE_RUNNING, std::memory_order_release);

            using Clock = std::chrono::steady_clock;
            auto now = Clock::now();
            const auto analysis_dt =
                std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(cfg_.analysis_period_s));
            const auto rec_dt =
                std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(kRecordTickS));
            const auto pps_emit_dt =
                std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(kPpsEmitPeriodS));
            const auto poll_dt = std::chrono::milliseconds(50);

            auto next_analysis = now;
            auto next_rec = now + rec_dt;
            auto next_pps_emit = now;

            bool failed = false;
            while (!stop_req_.load(std::memory_order_acquire)) {
                if (source_exhausted_.load(std::memory_order_acquire)) {
                    exhausted_.store(true, std::memory_order_release);
                    break;
                }
                if (external_done_.load(std::memory_order_acquire)) {
                    const bool ex = external_exhausted_.load(std::memory_order_acquire);
                    exhausted_.store(ex, std::memory_order_release);
                    if (!ex) failed = true;
                    break;
                }
                if (!device_still_active()) {
                    set_error("El dispositivo de audio dejó de enviar datos.");
                    failed = true;
                    break;
                }

                now = Clock::now();
                if (writer_ && now >= next_rec) {
                    drain_recording();
                    next_rec = std::max(next_rec + rec_dt, now);
                }
                if (cfg_.mode == ADVTG_LIVE_MODE_MEASURE && now >= next_analysis) {
                    if (writer_) drain_recording();
                    run_measure_update();
                    next_analysis = std::max(next_analysis + analysis_dt, now);
                }
                if (cfg_.mode == ADVTG_LIVE_MODE_PPS) {
                    feed_pps();
                    if (now >= next_pps_emit) {
                        publish_pps();
                        next_pps_emit = std::max(next_pps_emit + pps_emit_dt, now);
                    }
                }

                auto wake_at = Clock::now() + poll_dt;
                if (cfg_.mode == ADVTG_LIVE_MODE_MEASURE && next_analysis < wake_at) {
                    wake_at = next_analysis;
                }
                if (writer_ && next_rec < wake_at) wake_at = next_rec;
                if (cfg_.mode == ADVTG_LIVE_MODE_PPS && next_pps_emit < wake_at) {
                    wake_at = next_pps_emit;
                }

                std::unique_lock<std::mutex> lk(wake_mu_);
                wake_cv_.wait_until(lk, wake_at, [this] {
                    return stop_req_.load(std::memory_order_acquire) ||
                           source_exhausted_.load(std::memory_order_acquire) ||
                           external_done_.load(std::memory_order_acquire);
                });
            }

            state_.store(ADVTG_LIVE_STATE_STOPPING, std::memory_order_release);
            close_source();
            close_recorder();
            if (cfg_.mode == ADVTG_LIVE_MODE_MEASURE) {
                run_measure_update();
            } else if (cfg_.mode == ADVTG_LIVE_MODE_PPS) {
                feed_pps();
                publish_pps();
            }
            state_.store(failed ? ADVTG_LIVE_STATE_ERROR : ADVTG_LIVE_STATE_FINISHED,
                         std::memory_order_release);
        } catch (const std::exception& e) {
            close_source();
            close_recorder();
            set_error(std::string("Error en LiveRuntime: ") + e.what());
            state_.store(ADVTG_LIVE_STATE_ERROR, std::memory_order_release);
        } catch (...) {
            close_source();
            close_recorder();
            set_error("Error desconocido en LiveRuntime");
            state_.store(ADVTG_LIVE_STATE_ERROR, std::memory_order_release);
        }
    }

    advtg_live_config cfg_{};
    double fs_ = 48000.0;
    std::string pa_lib_path_;
    std::string replay_path_;
    std::string record_path_;
    std::vector<std::pair<std::string, std::string>> record_tags_;

    std::unique_ptr<runtime::NativeSampleStream> stream_;
    std::unique_ptr<session::MeasurementSession> session_;
    advtg_pps_detector* pps_det_ = nullptr;
    advtg_pps_calibrator* pps_cal_ = nullptr;

    mutable std::mutex cap_mu_;
#if ADVTG_WITH_AUDIO_CAPTURE
    std::unique_ptr<runtime::NativeAudioCapture> cap_;
#endif
    std::vector<float> source_samples_;
    std::thread producer_thread_;
    std::mutex prod_mu_;
    std::condition_variable prod_cv_;
    bool prod_stop_ = false;

    std::thread worker_thread_;
    std::mutex wake_mu_;
    std::condition_variable wake_cv_;

    advtg_audio_writer* writer_ = nullptr;
    std::int64_t rec_idx_ = 0;
    std::int64_t rec_lost_ = 0;
    std::vector<double> rec_scratch_;

    std::int64_t pps_idx_ = 0;
    std::int64_t pps_lost_local_ = 0;
    std::vector<double> pps_scratch_;
    std::vector<advtg_pps_pulse> pps_pulses_tmp_;
    std::vector<double> pps_idx_tmp_;

    // Consumer-only state (single GUI thread, no lock needed).
    Playout playout_;
    std::vector<float> wave_scratch_;
    std::vector<float> level_scratch_;
    std::int64_t last_level_idx_ = 0;
    SnapshotSlot consumer_slot_;
    PpsSlot consumer_pps_;
    std::uint64_t consumer_pps_seq_ = 0;

    // Worker-only staging slot swapped into snap_ring_ under snap_mu_.
    SnapshotSlot staging_slot_;
    mutable std::mutex snap_mu_;
    std::vector<SnapshotSlot> snap_ring_;
    std::size_t snap_head_ = 0;
    std::size_t snap_count_ = 0;

    mutable std::mutex pps_mu_;
    PpsSlot latest_pps_;

    mutable std::mutex err_mu_;
    std::string error_;

    // Cross-thread atomics aligned to avoid false sharing.
    alignas(kCacheLine) std::atomic<int> state_{ADVTG_LIVE_STATE_IDLE};
    std::atomic<bool> stop_req_{false};
    std::atomic<bool> source_exhausted_{false};
    std::atomic<bool> external_done_{false};
    std::atomic<bool> external_exhausted_{true};
    std::atomic<bool> exhausted_{false};
    std::atomic<int> open_blocksize_{0};
    std::atomic<int> open_high_latency_{1};
    std::atomic<int> channels_{1};
    std::atomic<double> actual_fs_{0.0};

    alignas(kCacheLine) std::atomic<std::int64_t> prod_status_flags_{0};
    std::atomic<std::int64_t> prod_callbacks_{0};
    std::atomic<std::int64_t> prod_callback_errors_{0};
    std::atomic<std::int64_t> prod_max_cb_ns_{0};

    alignas(kCacheLine) std::atomic<std::uint64_t> snapshot_seq_{0};
    std::atomic<std::uint64_t> updates_{0};
    std::atomic<std::uint64_t> snapshots_dropped_{0};
    std::atomic<std::int64_t> max_analysis_ns_{0};
    std::atomic<std::int64_t> recorded_frames_{0};
    std::atomic<std::int64_t> recorded_lost_{0};
    std::atomic<std::int64_t> pps_lost_{0};
    std::atomic<std::uint64_t> pps_seq_{0};
};

}  // namespace advtg::live

struct advtg_live_runtime {
    advtg::live::LiveRuntime impl;
    explicit advtg_live_runtime(const advtg_live_config& cfg) : impl(cfg) {}
};

namespace {
thread_local std::string g_live_error;
}  // namespace

extern "C" {

ADVTG_C_API void advtg_live_config_default(advtg_live_config* cfg, double sample_rate, double bph) {
    if (!cfg) return;
    std::memset(cfg, 0, sizeof *cfg);
    advtg_session_config_default(&cfg->session, sample_rate, bph);
    advtg_synth_config_default(&cfg->synth);
    cfg->synth.sample_rate = static_cast<std::int32_t>(std::llround(sample_rate));
    cfg->synth.bph = bph;
    cfg->mode = ADVTG_LIVE_MODE_MEASURE;
    cfg->source = ADVTG_LIVE_SOURCE_DEVICE;
    cfg->device_id = -1;
    cfg->blocksize = 1024;
    cfg->high_latency = 1;
    cfg->waveform_bins = 960;
    cfg->buffer_s = 10.0;
    cfg->analysis_period_s = 0.25;
    cfg->waveform_window_s = 0.6;
    cfg->replay_speed = 1.0;
    cfg->pps_threshold_sigma = 8.0;
    cfg->pps_nominal_period_s = 1.0;
    cfg->pps_reference_sigma_ppm = 0.05;
    cfg->perf_offset_ns = 0;
}

ADVTG_C_API advtg_live_runtime* advtg_live_create(const advtg_live_config* cfg) {
    if (!cfg) {
        g_live_error = "cfg is NULL";
        return nullptr;
    }
    try {
        return new advtg_live_runtime(*cfg);
    } catch (const std::exception& e) {
        g_live_error = e.what();
    } catch (...) {
        g_live_error = "unknown error creating live runtime";
    }
    return nullptr;
}

ADVTG_C_API void advtg_live_destroy(advtg_live_runtime* rt) {
    delete rt;
}

ADVTG_C_API int advtg_live_start(advtg_live_runtime* rt) {
    if (!rt) return ADVTG_ERR_INVALID;
    try {
        return rt->impl.start();
    } catch (const std::exception& e) {
        g_live_error = e.what();
        return ADVTG_ERR_INVALID;
    } catch (...) {
        return ADVTG_ERR_INVALID;
    }
}

ADVTG_C_API int advtg_live_stop(advtg_live_runtime* rt) {
    if (!rt) return ADVTG_ERR_INVALID;
    try {
        return rt->impl.stop();
    } catch (...) {
        return ADVTG_ERR_INVALID;
    }
}

ADVTG_C_API void* advtg_live_stream(advtg_live_runtime* rt) {
    return rt ? static_cast<void*>(rt->impl.stream()) : nullptr;
}

ADVTG_C_API void advtg_live_external_finish(advtg_live_runtime* rt, int exhausted,
                                            const char* error_msg) {
    if (rt) rt->impl.external_finish(exhausted != 0, error_msg);
}

ADVTG_C_API int advtg_live_status_get(const advtg_live_runtime* rt, advtg_live_status* out) {
    if (!rt || !out) return ADVTG_ERR_INVALID;
    rt->impl.status_get(out);
    return ADVTG_OK;
}

ADVTG_C_API int advtg_live_poll_snapshot(advtg_live_runtime* rt, advtg_snapshot* out) {
    if (!rt) return ADVTG_ERR_INVALID;
    try {
        return rt->impl.poll_snapshot(out);
    } catch (...) {
        return ADVTG_ERR_INVALID;
    }
}

ADVTG_C_API int64_t advtg_live_snapshot_waveform(const advtg_live_runtime* rt, double* out,
                                                 int64_t cap) {
    if (!rt || !rt->impl.consumer_slot().valid) return 0;
    const auto& v = rt->impl.consumer_slot().waveform;
    const auto n = static_cast<std::int64_t>(v.size());
    if (out && cap > 0 && n > 0) {
        std::memcpy(out, v.data(), static_cast<std::size_t>(std::min(n, cap)) * sizeof(double));
    }
    return n;
}

ADVTG_C_API int64_t advtg_live_snapshot_tape(const advtg_live_runtime* rt, double* time_s,
                                             double* offset_ms, int8_t* parity, int64_t cap) {
    if (!rt || !rt->impl.consumer_slot().valid) return 0;
    const auto& s = rt->impl.consumer_slot();
    const auto n = static_cast<std::int64_t>(s.tape_t.size());
    if (cap > 0 && n > 0) {
        const auto m = static_cast<std::size_t>(std::min(n, cap));
        if (time_s) std::memcpy(time_s, s.tape_t.data(), m * sizeof(double));
        if (offset_ms) std::memcpy(offset_ms, s.tape_off_ms.data(), m * sizeof(double));
        if (parity) std::memcpy(parity, s.tape_par.data(), m * sizeof(std::int8_t));
    }
    return n;
}

ADVTG_C_API int64_t advtg_live_snapshot_metric_windows(const advtg_live_runtime* rt,
                                                       advtg_window_rate* out, int64_t cap) {
    if (!rt || !rt->impl.consumer_slot().valid) return 0;
    const auto& v = rt->impl.consumer_slot().windows;
    const auto n = static_cast<std::int64_t>(v.size());
    if (out && cap > 0 && n > 0) {
        std::memcpy(out, v.data(),
                    static_cast<std::size_t>(std::min(n, cap)) * sizeof(advtg_window_rate));
    }
    return n;
}

ADVTG_C_API int32_t advtg_live_snapshot_metric_warnings(const advtg_live_runtime* rt, char* buf,
                                                        int32_t cap) {
    if (!rt || !rt->impl.consumer_slot().valid) {
        if (buf && cap > 0) buf[0] = '\0';
        return 0;
    }
    const auto& s = rt->impl.consumer_slot().metric_warnings;
    if (buf && cap > 0) {
        const std::size_t n = std::min<std::size_t>(s.size(), static_cast<std::size_t>(cap - 1));
        if (n) std::memcpy(buf, s.data(), n);
        buf[n] = '\0';
    }
    return static_cast<std::int32_t>(s.size());
}

ADVTG_C_API int32_t advtg_live_snapshot_detector_warnings(const advtg_live_runtime* rt, char* buf,
                                                          int32_t cap) {
    if (!rt || !rt->impl.consumer_slot().valid) {
        if (buf && cap > 0) buf[0] = '\0';
        return 0;
    }
    const auto& s = rt->impl.consumer_slot().detector_warnings;
    if (buf && cap > 0) {
        const std::size_t n = std::min<std::size_t>(s.size(), static_cast<std::size_t>(cap - 1));
        if (n) std::memcpy(buf, s.data(), n);
        buf[n] = '\0';
    }
    return static_cast<std::int32_t>(s.size());
}

ADVTG_C_API int32_t advtg_live_snapshot_metric_warning_codes(const advtg_live_runtime* rt,
                                                             advtg_warning* out, int32_t cap) {
    if (!rt || !rt->impl.consumer_slot().valid) return 0;
    const auto& v = rt->impl.consumer_slot().metric_warning_codes;
    const auto n = static_cast<std::int32_t>(v.size());
    if (out && cap > 0 && n > 0) {
        std::memcpy(out, v.data(),
                    static_cast<std::size_t>(std::min(n, cap)) * sizeof(advtg_warning));
    }
    return n;
}

ADVTG_C_API int32_t advtg_live_snapshot_detector_warning_codes(const advtg_live_runtime* rt,
                                                               advtg_warning* out, int32_t cap) {
    if (!rt || !rt->impl.consumer_slot().valid) return 0;
    const auto& v = rt->impl.consumer_slot().detector_warning_codes;
    const auto n = static_cast<std::int32_t>(v.size());
    if (out && cap > 0 && n > 0) {
        std::memcpy(out, v.data(),
                    static_cast<std::size_t>(std::min(n, cap)) * sizeof(advtg_warning));
    }
    return n;
}

ADVTG_C_API int advtg_live_poll_pps(advtg_live_runtime* rt, advtg_pps_estimate* out) {
    if (!rt) return ADVTG_ERR_INVALID;
    try {
        return rt->impl.poll_pps(out);
    } catch (...) {
        return ADVTG_ERR_INVALID;
    }
}

ADVTG_C_API int64_t advtg_live_pps_residuals(const advtg_live_runtime* rt, double* t_s,
                                             double* residual_us, int64_t cap) {
    if (!rt || !rt->impl.consumer_pps().valid) return 0;
    const auto& p = rt->impl.consumer_pps();
    const auto n = static_cast<std::int64_t>(p.t_s.size());
    if (cap > 0 && n > 0) {
        const auto m = static_cast<std::size_t>(std::min(n, cap));
        if (t_s) std::memcpy(t_s, p.t_s.data(), m * sizeof(double));
        if (residual_us) std::memcpy(residual_us, p.residual_us.data(), m * sizeof(double));
    }
    return n;
}

ADVTG_C_API int64_t advtg_live_read_waveform(advtg_live_runtime* rt, double* time_ms,
                                             double* values, int64_t cap) {
    if (!rt) return 0;
    try {
        return rt->impl.read_waveform(time_ms, values, cap);
    } catch (...) {
        return 0;
    }
}

ADVTG_C_API int advtg_live_read_level(advtg_live_runtime* rt, advtg_live_level* out) {
    if (!rt || !out) return ADVTG_ERR_INVALID;
    try {
        return rt->impl.read_level(out);
    } catch (...) {
        return ADVTG_ERR_INVALID;
    }
}

ADVTG_C_API const char* advtg_live_last_error(const advtg_live_runtime* rt) {
    if (rt) {
        g_live_error = rt->impl.last_error_copy();
    }
    return g_live_error.c_str();
}

}  // extern "C"
