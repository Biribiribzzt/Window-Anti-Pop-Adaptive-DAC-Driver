#include "drift_resampler.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace echoa {

namespace {

inline double clamp_sample(float v) {
    if (!(v >= -1.0f && v <= 1.0f)) {
        // Handle NaN cleanly as silence, or clamp +/-inf.
        if (std::isnan(v)) {
            return 0.0;
        }
        return (v > 1.0f) ? 1.0 : -1.0;
    }
    return static_cast<double>(v);
}

inline void write_le16(uint8_t* dst, int16_t val) {
    const uint16_t u = static_cast<uint16_t>(val);
    dst[0] = static_cast<uint8_t>(u & 0xFFu);
    dst[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
}

inline void write_le24(uint8_t* dst, int32_t val) {
    const uint32_t u = static_cast<uint32_t>(val);
    dst[0] = static_cast<uint8_t>(u & 0xFFu);
    dst[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
}

inline void write_le32(uint8_t* dst, int32_t val) {
    const uint32_t u = static_cast<uint32_t>(val);
    dst[0] = static_cast<uint8_t>(u & 0xFFu);
    dst[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((u >> 24) & 0xFFu);
}

}  // namespace

DriftResampler::DriftResampler(const ResamplerConfig& cfg) {
    reset(cfg);
}

void DriftResampler::reset(const ResamplerConfig& cfg) {
    cfg_ = cfg;
    integral_ = 0.0;
    phase_ = 0.0;
    primed_ = false;
    smoothed_fill_frames_ = 0.0;
    fill_filter_init_ = false;
    std::memset(hist_, 0, sizeof(hist_));
    current_ppm_.store(0.0, std::memory_order_relaxed);
    last_fill_frames_.store(0.0, std::memory_order_relaxed);
    target_fill_frames_.store(std::max(64.0, cfg.target_fill_frames), std::memory_order_release);
    smoothed_fill_frames_ = 0.0;
    fill_filter_init_ = false;
    underruns_.store(0, std::memory_order_relaxed);
}

void DriftResampler::set_target_fill_frames(double frames) {
    const double clamped = std::max(64.0, frames);
    target_fill_frames_.store(clamped, std::memory_order_release);
}

double DriftResampler::target_fill_frames() const {
    return target_fill_frames_.load(std::memory_order_acquire);
}

float DriftResampler::hermite4(float xm1, float x0, float x1, float x2, double t) {
    const double d_xm1 = static_cast<double>(xm1);
    const double d_x0 = static_cast<double>(x0);
    const double d_x1 = static_cast<double>(x1);
    const double d_x2 = static_cast<double>(x2);

    const double c0 = d_x0;
    const double c1 = 0.5 * (d_x1 - d_xm1);
    const double c2 = d_xm1 - 2.5 * d_x0 + 2.0 * d_x1 - 0.5 * d_x2;
    const double c3 = 0.5 * (d_x2 - d_xm1) + 1.5 * (d_x0 - d_x1);

    return static_cast<float>(((c3 * t + c2) * t + c1) * t + c0);
}

size_t DriftResampler::process(SpscRing<float>& in_samples,
                               float* out_stereo,
                               size_t out_frames,
                               double explicit_ratio_override) {
    if (out_stereo == nullptr || out_frames == 0) {
        return 0;
    }

    const double fill_frames = static_cast<double>(in_samples.available_read() / 2);
    last_fill_frames_.store(fill_frames, std::memory_order_relaxed);

    const double max_trim = std::max(0.0, cfg_.max_trim_ppm) * 1.0e-6;
    const double target_frames = target_fill_frames_.load(std::memory_order_acquire);
    const double sr = (cfg_.sample_rate > 0.0) ? cfg_.sample_rate : 48000.0;
    const double dt_sec = static_cast<double>(out_frames) / sr;
    double filtered_fill = fill_frames;
    if (cfg_.fill_smooth_sec > 0.0) {
        if (!fill_filter_init_) {
            smoothed_fill_frames_ = fill_frames;
            fill_filter_init_ = true;
        } else {
            const double alpha = 1.0 - std::exp(-dt_sec / cfg_.fill_smooth_sec);
            smoothed_fill_frames_ += alpha * (fill_frames - smoothed_fill_frames_);
        }
        filtered_fill = smoothed_fill_frames_;
    }
    const double rate_scale = 48000.0 / sr;
    const double error = (filtered_fill - target_frames) * rate_scale;
    const double dt_units = static_cast<double>(out_frames) / (sr * 0.01);

    // Candidate PI trim before anti-windup update.
    const double base_trim = (explicit_ratio_override > 0.0) ? (explicit_ratio_override - 1.0) : 0.0;
    const double candidate_integral = integral_ + (error * dt_units);
    const double unclamped_trim = base_trim + (cfg_.kp * error) + (cfg_.ki * candidate_integral);

    // Anti-windup: only integrate when output is not saturated in the error's direction.
    const bool saturated_high = (unclamped_trim > max_trim) && (error > 0.0);
    const bool saturated_low = (unclamped_trim < -max_trim) && (error < 0.0);
    if (!saturated_high && !saturated_low) {
        integral_ = candidate_integral;
        if (cfg_.ki > 0.0 && max_trim > 0.0) {
            const double max_integral = max_trim / cfg_.ki;
            integral_ = std::clamp(integral_, -max_integral, max_integral);
        }
    }

    const double raw_trim = base_trim + (cfg_.kp * error) + (cfg_.ki * integral_);
    const double clamped_trim = std::clamp(raw_trim, -max_trim, max_trim);
    const double ratio = 1.0 + clamped_trim;
    current_ppm_.store(clamped_trim * 1.0e6, std::memory_order_relaxed);

    if (!primed_) {
        if (in_samples.available_read() < 8) {
            std::fill_n(out_stereo, out_frames * 2, 0.0f);
            underruns_.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        float init_buf[8]{};
        in_samples.pop(init_buf, 8);
        for (int k = 0; k < 4; ++k) {
            hist_[k][0] = init_buf[k * 2 + 0];
            hist_[k][1] = init_buf[k * 2 + 1];
        }
        phase_ = 0.0;
        primed_ = true;
    }

    for (size_t i = 0; i < out_frames; ++i) {
        while (phase_ >= 1.0) {
            float next_frame[2]{};
            if (in_samples.pop(next_frame, 2) < 2) {
                std::fill_n(out_stereo + (i * 2), (out_frames - i) * 2, 0.0f);
                underruns_.fetch_add(1, std::memory_order_relaxed);
                return i;
            }
            hist_[0][0] = hist_[1][0];
            hist_[0][1] = hist_[1][1];
            hist_[1][0] = hist_[2][0];
            hist_[1][1] = hist_[2][1];
            hist_[2][0] = hist_[3][0];
            hist_[2][1] = hist_[3][1];
            hist_[3][0] = next_frame[0];
            hist_[3][1] = next_frame[1];
            phase_ -= 1.0;
        }

        out_stereo[i * 2 + 0] = hermite4(hist_[0][0], hist_[1][0], hist_[2][0], hist_[3][0], phase_);
        out_stereo[i * 2 + 1] = hermite4(hist_[0][1], hist_[1][1], hist_[2][1], hist_[3][1], phase_);
        phase_ += ratio;
    }

    return out_frames;
}

double DriftResampler::current_ppm() const {
    return current_ppm_.load(std::memory_order_relaxed);
}

double DriftResampler::last_fill_frames() const {
    return last_fill_frames_.load(std::memory_order_relaxed);
}

uint64_t DriftResampler::underruns() const {
    return underruns_.load(std::memory_order_relaxed);
}

AdaptiveBufferController::AdaptiveBufferController(const AdaptiveBufferConfig& cfg)
    : cfg_(cfg) {
    if (cfg_.steps_ms.empty()) {
        cfg_.steps_ms = {16, 24, 32, 48};
    }
    if (cfg_.step_up_cooldown_sec < 0.0) {
        cfg_.step_up_cooldown_sec = 0.0;
    }
    if (cfg_.step_down_clean_sec <= 0.0) {
        cfg_.step_down_clean_sec = 300.0;
    }
}

void AdaptiveBufferController::reset(uint64_t initial_underruns, double now_sec) {
    idx_ = 0;
    prev_underruns_ = initial_underruns;
    last_underrun_sec_ = now_sec;
    last_step_change_sec_ = now_sec;
    initialized_ = true;
}

bool AdaptiveBufferController::update(uint64_t total_underruns, double now_sec, uint32_t& out_target_ms) {
    if (!initialized_) {
        reset(total_underruns, now_sec);
        out_target_ms = current_ms();
        return false;
    }

    if (total_underruns > prev_underruns_) {
        prev_underruns_ = total_underruns;
        last_underrun_sec_ = now_sec;
        if (idx_ + 1 < cfg_.steps_ms.size() &&
            (now_sec - last_step_change_sec_) >= cfg_.step_up_cooldown_sec) {
            ++idx_;
            last_step_change_sec_ = now_sec;
            out_target_ms = current_ms();
            return true;
        }
    } else if (idx_ > 0 &&
               (now_sec - last_underrun_sec_) >= cfg_.step_down_clean_sec &&
               (now_sec - last_step_change_sec_) >= cfg_.step_down_clean_sec) {
        --idx_;
        last_step_change_sec_ = now_sec;
        out_target_ms = current_ms();
        return true;
    }

    out_target_ms = current_ms();
    return false;
}

uint32_t AdaptiveBufferController::current_ms() const {
    return cfg_.steps_ms[std::min(idx_, cfg_.steps_ms.size() - 1)];
}

uint32_t AdaptiveBufferController::max_ms() const {
    uint32_t m = cfg_.steps_ms.front();
    for (uint32_t v : cfg_.steps_ms) {
        if (v > m) {
            m = v;
        }
    }
    return m;
}

void pack_pcm(const float* stereo_in,
              size_t frames,
              uint8_t bit_depth,
              uint8_t subslot_bytes,
              uint8_t* out_bytes) {
    if (stereo_in == nullptr || out_bytes == nullptr || frames == 0 || subslot_bytes == 0) {
        return;
    }

    const size_t total_samples = frames * 2;
    for (size_t i = 0; i < total_samples; ++i) {
        const double d = clamp_sample(stereo_in[i]);
        uint8_t* dst = out_bytes + (i * subslot_bytes);

        if (bit_depth == 16 && subslot_bytes == 2) {
            const double scaled = std::clamp(d * 32768.0, -32768.0, 32767.0);
            const int16_t val = static_cast<int16_t>(std::llround(scaled));
            write_le16(dst, val);
        } else if (bit_depth == 24 && subslot_bytes == 3) {
            const double scaled = std::clamp(d * 8388608.0, -8388608.0, 8388607.0);
            const int32_t val = static_cast<int32_t>(std::llround(scaled));
            write_le24(dst, val);
        } else if (bit_depth == 24 && subslot_bytes == 4) {
            // UAC2 Type I PCM: 24-bit sample left-justified (MSB-aligned) in 4-byte subslot, LSB zero-padded.
            const double scaled = std::clamp(d * 8388608.0, -8388608.0, 8388607.0);
            const int32_t val24 = static_cast<int32_t>(std::llround(scaled));
            const uint32_t aligned = static_cast<uint32_t>(val24) << 8;
            write_le32(dst, static_cast<int32_t>(aligned));
        } else if (bit_depth == 32 && subslot_bytes == 4) {
            const double scaled = std::clamp(d * 2147483648.0, -2147483648.0, 2147483647.0);
            const int32_t val = static_cast<int32_t>(std::llround(scaled));
            write_le32(dst, val);
        } else {
            std::memset(dst, 0, subslot_bytes);
        }
    }
}

}  // namespace echoa
