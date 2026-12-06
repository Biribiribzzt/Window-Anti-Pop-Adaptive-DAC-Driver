#pragma once

#include "spsc_ring.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace echoa {

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring name;
    bool is_capture = false;
};

struct WasapiStats {
    uint64_t frames_captured = 0;
    uint64_t glitches = 0;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    std::wstring active_device_name;
};

class WasapiCapture {
public:
    WasapiCapture() = default;
    ~WasapiCapture();

    WasapiCapture(const WasapiCapture&) = delete;
    WasapiCapture& operator=(const WasapiCapture&) = delete;

    /// Lists all active WASAPI Capture and Render endpoints.
    static std::vector<AudioDeviceInfo> list_devices();

    /// Queries the active mix sample rate (Hz) of the matched capture/render endpoint
    /// (or default capture/render endpoint if device_substr is empty). Returns 0 on failure.
    static uint32_t query_device_sample_rate(const std::wstring& device_substr);

    /// Starts capturing stereo float32 samples into ring_samples.
    /// Matches capture endpoints by case-insensitive substring, or falls back to
    /// WASAPI loopback if matching an active render endpoint.
    bool start(const std::wstring& device_substr,
               uint32_t target_rate,
               SpscRing<float>& ring_samples,
               std::string& err);

    void stop();

    WasapiStats stats() const;

private:
    void capture_thread_main(std::wstring device_substr,
                             uint32_t target_rate,
                             SpscRing<float>* ring_samples,
                             void* startup_promise_ptr);

    std::thread thread_;
    void* stop_event_{nullptr};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};

    std::atomic<uint64_t> frames_captured_{0};
    std::atomic<uint64_t> glitches_{0};
    mutable std::mutex stats_mutex_;
    uint32_t sample_rate_{0};
    uint16_t channels_{0};
    std::wstring active_device_name_;
};

struct VolumeState {
    float linear_gain = 1.0f;
    float scalar = 1.0f;
    float level_db = 0.0f;
    bool muted = false;
    bool active = false;
};

class WindowsVolumeMonitor {
public:
    WindowsVolumeMonitor();
    ~WindowsVolumeMonitor();
    WindowsVolumeMonitor(const WindowsVolumeMonitor&) = delete;
    WindowsVolumeMonitor& operator=(const WindowsVolumeMonitor&) = delete;

    bool start(const std::wstring& device_hint, std::string& err);
    void stop();
    VolumeState state() const;
    float linear_gain() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace echoa
