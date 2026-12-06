#pragma once

#include "spsc_ring.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace echoa {

struct ResamplerConfig {
    double target_fill_frames = 768.0;
    double sample_rate = 48000.0;
    double kp = 1.0e-5;
    double ki = 1.0e-7;
    double max_trim_ppm = 500.0;
    double fill_smooth_sec = 0.15;
};

/// 4-point Hermite cubic fractional stereo resampler driven by a PI fill-level controller.
class DriftResampler {
public:
    explicit DriftResampler(const ResamplerConfig& cfg = {});

    void reset(const ResamplerConfig& cfg);

    /// Lock-free update of target SPSC ring fill level in stereo frames.
    void set_target_fill_frames(double frames);
    double target_fill_frames() const;

    /// Resamples stereo frames from in_samples into out_stereo.
    /// Fills silence on underrun and increments underruns().
    size_t process(SpscRing<float>& in_samples,
                   float* out_stereo,
                   size_t out_frames,
                   double explicit_ratio_override = 0.0);

    double current_ppm() const;
    double last_fill_frames() const;
    uint64_t underruns() const;

private:
    static float hermite4(float xm1, float x0, float x1, float x2, double t);

    ResamplerConfig cfg_{};
    double integral_{0.0};
    double phase_{0.0};
    float hist_[4][2]{};
    bool primed_{false};
    double smoothed_fill_frames_{0.0};
    bool fill_filter_init_{false};

    std::atomic<double> current_ppm_{0.0};
    std::atomic<double> last_fill_frames_{0.0};
    std::atomic<double> target_fill_frames_{768.0};
    std::atomic<uint64_t> underruns_{0};
};

struct AdaptiveBufferConfig {
    std::vector<uint32_t> steps_ms = {16, 24, 32, 48};
    double step_up_cooldown_sec = 5.0;
    double step_down_clean_sec = 300.0; // 5 clean minutes
};

/// Hysteresis ladder controller that expands SPSC target fill on underruns
/// and steps back down slowly after sustained glitch-free playback.
class AdaptiveBufferController {
public:
    explicit AdaptiveBufferController(const AdaptiveBufferConfig& cfg = {});

    void reset(uint64_t initial_underruns = 0, double now_sec = 0.0);

    /// Evaluates total_underruns at monotonic timestamp now_sec.
    /// Returns true if the target buffer ms changed, writing the new value to out_target_ms.
    bool update(uint64_t total_underruns, double now_sec, uint32_t& out_target_ms);

    uint32_t current_ms() const;
    uint32_t max_ms() const;

private:
    AdaptiveBufferConfig cfg_{};
    size_t idx_{0};
    uint64_t prev_underruns_{0};
    double last_underrun_sec_{0.0};
    double last_step_change_sec_{-1.0e9};
    bool initialized_{false};
};

/// Packs interleaved stereo float32 samples into little-endian UAC2 PCM bytes.
/// Clamps to [-1.0f, 1.0f]; supports 16-bit/2-byte (S16_LE), 24-bit/3-byte (S24_3LE),
/// 24-bit/4-byte (S24_LE, MSB-aligned per UAC2), and 32-bit/4-byte (S32_LE).
void pack_pcm(const float* stereo_in,
              size_t frames,
              uint8_t bit_depth,
              uint8_t subslot_bytes,
              uint8_t* out_bytes);

}  // namespace echoa
