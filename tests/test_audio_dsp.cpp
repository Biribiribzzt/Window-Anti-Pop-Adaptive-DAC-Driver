#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "drift_resampler.hpp"
#include "spsc_ring.hpp"
#include "wasapi_capture.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;

bool check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] Line " << line << ": " << expr << "\n";
        return false;
    }
    return true;
}

#define EXPECT(expr)                         \
    do {                                     \
        if (!check((expr), #expr, __LINE__)) \
            return false;                    \
    } while (0)

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                  nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), len, nullptr, nullptr);
    return out;
}

bool test_spsc_ring() {
    std::cout << "[test] SpscRing capacity rounding, overrun/underrun, reset...\n";
    echoa::SpscRing<float> ring(257);
    EXPECT(ring.capacity() == 512);
    EXPECT(ring.available_read() == 0);
    EXPECT(ring.available_write() == 512);

    // Fill completely + trigger overrun.
    std::vector<float> src(600);
    for (size_t i = 0; i < src.size(); ++i) {
        src[i] = static_cast<float>(i);
    }
    size_t pushed = ring.push(src.data(), src.size());
    EXPECT(pushed == 512);
    EXPECT(ring.overrun_count() == 1);
    EXPECT(ring.available_read() == 512);
    EXPECT(ring.available_write() == 0);

    // Pop more than available -> trigger underrun.
    std::vector<float> dst(600, -1.0f);
    size_t popped = ring.pop(dst.data(), dst.size());
    EXPECT(popped == 512);
    EXPECT(ring.underrun_count() == 1);
    EXPECT(ring.available_read() == 0);
    for (size_t i = 0; i < 512; ++i) {
        EXPECT(dst[i] == static_cast<float>(i));
    }

    ring.reset();
    EXPECT(ring.available_read() == 0);
    EXPECT(ring.available_write() == 512);
    EXPECT(ring.overrun_count() == 0);
    EXPECT(ring.underrun_count() == 0);

    std::cout << "[test] SpscRing multi-threaded integrity & wrap-around (2,000,000 samples)...\n";
    constexpr size_t kTotalSamples = 2000000;
    std::atomic<bool> integrity_ok{true};

    std::thread producer([&]() {
        size_t sent = 0;
        std::vector<float> chunk(37);
        size_t step = 0;
        while (sent < kTotalSamples) {
            size_t n = std::min<size_t>(1 + (step % 37), kTotalSamples - sent);
            for (size_t i = 0; i < n; ++i) {
                chunk[i] = static_cast<float>(sent + i);
            }
            size_t offset = 0;
            while (offset < n) {
                size_t avail = ring.available_write();
                if (avail > 0) {
                    size_t w = std::min(avail, n - offset);
                    size_t actual = ring.push(chunk.data() + offset, w);
                    offset += actual;
                } else {
                    std::this_thread::yield();
                }
            }
            sent += n;
            ++step;
        }
    });

    std::thread consumer([&]() {
        size_t recvd = 0;
        std::vector<float> chunk(41);
        size_t step = 0;
        while (recvd < kTotalSamples) {
            size_t want = std::min<size_t>(1 + (step % 41), kTotalSamples - recvd);
            size_t avail = ring.available_read();
            if (avail == 0) {
                std::this_thread::yield();
                continue;
            }
            size_t n = ring.pop(chunk.data(), std::min(avail, want));
            for (size_t i = 0; i < n; ++i) {
                if (chunk[i] != static_cast<float>(recvd + i)) {
                    integrity_ok.store(false, std::memory_order_relaxed);
                    return;
                }
            }
            recvd += n;
            ++step;
        }
    });

    producer.join();
    consumer.join();

    EXPECT(integrity_ok.load());
    EXPECT(ring.available_read() == 0);
    EXPECT(ring.overrun_count() == 0);
    EXPECT(ring.underrun_count() == 0);
    return true;
}

bool run_drift_scenario(double drift_ppm) {
    constexpr double kSampleRate = 48000.0;
    constexpr double kTargetFillFrames = 768.0;
    constexpr size_t kBlockFrames = 96;          // 2 ms URB block
    constexpr size_t kSteps = 7500;              // 720,000 frames (> 500,000)
    constexpr size_t kTotalOutFrames = kBlockFrames * kSteps;

    echoa::SpscRing<float> ring(8192);  // 4096 stereo frames capacity
    echoa::ResamplerConfig cfg;
    cfg.target_fill_frames = kTargetFillFrames;
    cfg.sample_rate = kSampleRate;
    cfg.kp = 1.0e-5;
    cfg.ki = 1.0e-7;
    cfg.max_trim_ppm = 500.0;
    echoa::DriftResampler resampler(cfg);

    uint64_t in_frame_idx = 0;
    auto push_frames = [&](size_t n) {
        std::vector<float> buf(n * 2);
        for (size_t i = 0; i < n; ++i) {
            const double ph = kTwoPi * 1000.0 * static_cast<double>(in_frame_idx) / kSampleRate;
            buf[i * 2 + 0] = static_cast<float>(std::sin(ph));
            buf[i * 2 + 1] = static_cast<float>(std::cos(ph));
            ++in_frame_idx;
        }
        ring.push(buf.data(), n * 2);
    };

    // Pre-fill ring to target_fill_frames.
    push_frames(static_cast<size_t>(kTargetFillFrames));

    double prod_acc = 0.0;
    const double prod_per_step = static_cast<double>(kBlockFrames) * (1.0 + drift_ppm * 1.0e-6);
    std::vector<float> out_block(kBlockFrames * 2);

    double min_fill = 1e9;
    double max_fill = 0.0;
    double sum_sq = 0.0;

    for (size_t s = 0; s < kSteps; ++s) {
        size_t produced = resampler.process(ring, out_block.data(), kBlockFrames);
        EXPECT(produced == kBlockFrames);

        prod_acc += prod_per_step;
        const size_t to_push = static_cast<size_t>(std::floor(prod_acc));
        prod_acc -= static_cast<double>(to_push);
        if (to_push > 0) {
            push_frames(to_push);
        }

        const double fill = resampler.last_fill_frames();
        min_fill = std::min(min_fill, fill);
        max_fill = std::max(max_fill, fill);

        for (size_t i = 0; i < out_block.size(); ++i) {
            EXPECT(std::isfinite(out_block[i]));
            EXPECT(std::fabs(out_block[i]) <= 1.05f);
            sum_sq += static_cast<double>(out_block[i]) * static_cast<double>(out_block[i]);
        }
    }

    const double final_ppm = resampler.current_ppm();
    const double final_fill = resampler.last_fill_frames();
    const double rms = std::sqrt(sum_sq / static_cast<double>(kTotalOutFrames * 2));

    std::cout << "  drift=" << std::showpos << std::fixed << std::setprecision(1) << drift_ppm << std::noshowpos
              << " ppm -> final_ppm=" << std::setprecision(2) << final_ppm
              << " final_fill=" << std::setprecision(1) << final_fill
              << " (range " << min_fill << ".." << max_fill << ")"
              << " rms=" << std::setprecision(4) << rms << "\n";

    EXPECT(resampler.underruns() == 0);
    EXPECT(ring.underrun_count() == 0);
    EXPECT(ring.overrun_count() == 0);
    EXPECT(std::fabs(final_ppm - drift_ppm) <= 15.0);
    EXPECT(std::fabs(final_fill - kTargetFillFrames) <= 5.0);
    EXPECT(min_fill > kTargetFillFrames - 40.0);
    EXPECT(max_fill < kTargetFillFrames + 40.0);
    EXPECT(rms > 0.65 && rms < 0.75);
    return true;
}

bool test_drift_resampler() {
    std::cout << "[test] DriftResampler PI stability (+100 ppm & -100 ppm over 720,000 frames)...\n";
    EXPECT(run_drift_scenario(+100.0));
    EXPECT(run_drift_scenario(-100.0));

    // Also verify underrun silence handling and explicit ratio override.
    echoa::SpscRing<float> empty_ring(64);
    echoa::DriftResampler r;
    std::vector<float> out(32 * 2, 1.0f);
    size_t n = r.process(empty_ring, out.data(), 32, 1.0002);
    EXPECT(n == 0);
    EXPECT(r.underruns() == 1);
    EXPECT(std::fabs(r.current_ppm() - (-500.0)) < 1e-6);  // clamped at -max_trim_ppm
    for (float v : out) {
        EXPECT(v == 0.0f);
    }

    // With ring at exact target fill, explicit_ratio_override=1.0002 yields +200 ppm.
    echoa::SpscRing<float> filled_ring(4096);
    std::vector<float> zeros(768 * 2, 0.0f);
    filled_ring.push(zeros.data(), zeros.size());
    echoa::DriftResampler r2;
    n = r2.process(filled_ring, out.data(), 32, 1.0002);
    EXPECT(n == 32);
    EXPECT(std::fabs(r2.current_ppm() - 200.0) < 1e-3);
    return true;
}

bool test_pack_pcm() {
    std::cout << "[test] pack_pcm bit-exact 16 / 24(3-byte & 4-byte) / 32-bit packing...\n";
    // 3 stereo frames = 6 samples: -1.5 (clamp), -1.0, 0.0, +0.5, +1.0, +1.5 (clamp)
    const float in[6] = {-1.5f, -1.0f, 0.0f, 0.5f, 1.0f, 1.5f};

    // 1. S16_LE (16-bit, 2-byte subslot)
    {
        uint8_t out[6 * 2]{};
        echoa::pack_pcm(in, 3, 16, 2, out);
        const uint8_t expected[12] = {
            0x00, 0x80,  // -32768
            0x00, 0x80,  // -32768
            0x00, 0x00,  // 0
            0x00, 0x40,  // +16384
            0xFF, 0x7F,  // +32767
            0xFF, 0x7F   // +32767
        };
        EXPECT(std::memcmp(out, expected, sizeof(expected)) == 0);
    }

    // 2. S24_3LE (24-bit, 3-byte subslot)
    {
        uint8_t out[6 * 3]{};
        echoa::pack_pcm(in, 3, 24, 3, out);
        const uint8_t expected[18] = {
            0x00, 0x00, 0x80,  // -8388608
            0x00, 0x00, 0x80,  // -8388608
            0x00, 0x00, 0x00,  // 0
            0x00, 0x00, 0x40,  // +4194304
            0xFF, 0xFF, 0x7F,  // +8388607
            0xFF, 0xFF, 0x7F   // +8388607
        };
        EXPECT(std::memcmp(out, expected, sizeof(expected)) == 0);
    }

    // 3. S24_LE (24-bit, 4-byte subslot, MSB-aligned per UAC2)
    {
        uint8_t out[6 * 4]{};
        echoa::pack_pcm(in, 3, 24, 4, out);
        const uint8_t expected[24] = {
            0x00, 0x00, 0x00, 0x80,  // -8388608 << 8
            0x00, 0x00, 0x00, 0x80,  // -8388608 << 8
            0x00, 0x00, 0x00, 0x00,  // 0
            0x00, 0x00, 0x00, 0x40,  // +4194304 << 8
            0x00, 0xFF, 0xFF, 0x7F,  // +8388607 << 8
            0x00, 0xFF, 0xFF, 0x7F   // +8388607 << 8
        };
        EXPECT(std::memcmp(out, expected, sizeof(expected)) == 0);
    }

    // 4. S32_LE (32-bit, 4-byte subslot)
    {
        uint8_t out[6 * 4]{};
        echoa::pack_pcm(in, 3, 32, 4, out);
        const uint8_t expected[24] = {
            0x00, 0x00, 0x00, 0x80,  // -2147483648
            0x00, 0x00, 0x00, 0x80,  // -2147483648
            0x00, 0x00, 0x00, 0x00,  // 0
            0x00, 0x00, 0x00, 0x40,  // +1073741824
            0xFF, 0xFF, 0xFF, 0x7F,  // +2147483647
            0xFF, 0xFF, 0xFF, 0x7F   // +2147483647
        };
        EXPECT(std::memcmp(out, expected, sizeof(expected)) == 0);
    }

    // 5. NaN safety -> silence
    {
        const float nan_in[2] = {std::numeric_limits<float>::quiet_NaN(), 0.0f};
        uint8_t out[4]{0xAA, 0xAA, 0xAA, 0xAA};
        echoa::pack_pcm(nan_in, 1, 16, 2, out);
        const uint8_t expected[4] = {0x00, 0x00, 0x00, 0x00};
        EXPECT(std::memcmp(out, expected, sizeof(expected)) == 0);
    }

    return true;
}

bool test_wasapi_list_devices() {
    std::cout << "[test] WasapiCapture::list_devices() live smoke test...\n";
    auto devices = echoa::WasapiCapture::list_devices();
    std::cout << "  Found " << devices.size() << " active WASAPI endpoint(s):\n";
    for (const auto& d : devices) {
        EXPECT(!d.id.empty());
        EXPECT(!d.name.empty());
        std::cout << "    [" << (d.is_capture ? "Capture" : "Render ") << "] "
                  << wide_to_utf8(d.name) << "\n";
    }
    return true;
}

bool test_windows_volume_monitor() {
    std::cout << "[test] WindowsVolumeMonitor live smoke test...\n";
    bool has_render_endpoint = false;
    for (const auto& d : echoa::WasapiCapture::list_devices()) {
        if (!d.is_capture) {
            has_render_endpoint = true;
            break;
        }
    }
    if (!has_render_endpoint) {
        std::cout << "  [skip] No active WASAPI render endpoints present on host (headless CI VM).\n";
        EXPECT(echoa::WasapiCapture::query_device_sample_rate(L"") == 0);
        return true;
    }

    echoa::WindowsVolumeMonitor monitor;
    std::string err;
    if (!monitor.start(L"CABLE Output", err)) {
        std::cerr << "[FAIL] WindowsVolumeMonitor::start failed: " << err << "\n";
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    echoa::VolumeState st = monitor.state();
    const float gain = monitor.linear_gain();
    std::cout << "  active=" << (st.active ? "true" : "false")
              << " scalar=" << std::fixed << std::setprecision(3) << st.scalar
              << " level_db=" << std::setprecision(2) << st.level_db
              << " muted=" << (st.muted ? "true" : "false")
              << " linear_gain=" << std::setprecision(4) << gain << "\n";

    EXPECT(st.active);
    EXPECT(st.scalar >= 0.0f && st.scalar <= 1.0f);
    EXPECT(gain >= 0.0f && gain <= 1.0f);
    EXPECT(std::isfinite(st.level_db));

    monitor.stop();
    echoa::VolumeState stopped = monitor.state();
    EXPECT(!stopped.active);

    const uint32_t cable_rate = echoa::WasapiCapture::query_device_sample_rate(L"CABLE Output");
    const uint32_t default_rate = echoa::WasapiCapture::query_device_sample_rate(L"");
    std::cout << "  query_device_sample_rate(\"CABLE Output\")=" << cable_rate
              << " Hz, default=" << default_rate << " Hz\n";
    EXPECT(cable_rate == 0 || (cable_rate >= 8000 && cable_rate <= 768000));
    EXPECT(default_rate >= 8000 && default_rate <= 768000);
    return true;
}

bool test_adaptive_buffer_and_seamless_target() {
    std::cout << "[test] AdaptiveBufferController & seamless target_fill_frames transition...\n";

    // 1. AdaptiveBufferController ladder: 16 -> 24 -> 32 -> 48 on underruns, 300s clean step-down
    echoa::AdaptiveBufferController ctrl;
    EXPECT(ctrl.current_ms() == 16);
    EXPECT(ctrl.max_ms() == 48);

    uint32_t out_ms = 0;
    EXPECT(!ctrl.update(0, 0.0, out_ms));
    EXPECT(out_ms == 16);

    // Underrun within 5s cooldown? Wait: initial step_change was at t=0.0, so at t=2.0 it's ignored
    EXPECT(!ctrl.update(1, 2.0, out_ms));
    EXPECT(out_ms == 16);

    // At t=5.0, cooldown satisfied -> 16 -> 24
    EXPECT(ctrl.update(2, 5.0, out_ms));
    EXPECT(out_ms == 24);
    // Repeated underrun within cooldown (t=7.0) stays at 24
    EXPECT(!ctrl.update(5, 7.0, out_ms));
    EXPECT(out_ms == 24);
    // At t=12.0 -> 24 -> 32
    EXPECT(ctrl.update(6, 12.0, out_ms));
    EXPECT(out_ms == 32);
    // At t=17.0 -> 32 -> 48
    EXPECT(ctrl.update(7, 17.0, out_ms));
    EXPECT(out_ms == 48);
    // Further underruns stay clamped at 48
    EXPECT(!ctrl.update(99, 25.0, out_ms));
    EXPECT(out_ms == 48);

    // Clean for 299s since last underrun (t=25) -> still 48
    EXPECT(!ctrl.update(99, 324.0, out_ms));
    EXPECT(out_ms == 48);
    // Clean for 300s -> steps down 48 -> 32
    EXPECT(ctrl.update(99, 325.0, out_ms));
    EXPECT(out_ms == 32);
    // Must wait another 300s from step change -> 32 -> 24 at 625.0
    EXPECT(!ctrl.update(99, 624.0, out_ms));
    EXPECT(ctrl.update(99, 625.0, out_ms));
    EXPECT(out_ms == 24);
    // And 24 -> 16 at 925.0
    EXPECT(ctrl.update(99, 925.0, out_ms));
    EXPECT(out_ms == 16);
    // Floor at 16
    EXPECT(!ctrl.update(99, 1500.0, out_ms));
    EXPECT(out_ms == 16);

    // 2. Seamless DriftResampler::set_target_fill_frames (16ms -> 24ms -> 16ms at 48kHz)
    const size_t kRate = 48000;
    const size_t kBlock = 96; // 2 ms
    echoa::SpscRing<float> ring(16384);
    std::vector<float> initial(768 * 2, 0.25f); // 16 ms
    EXPECT(ring.push(initial.data(), initial.size()) == initial.size());

    echoa::ResamplerConfig rcfg;
    rcfg.target_fill_frames = 768.0; // 16 ms
    rcfg.sample_rate = static_cast<double>(kRate);
    echoa::DriftResampler resampler(rcfg);

    std::vector<float> in_blk(kBlock * 2, 0.25f);
    std::vector<float> out_blk(kBlock * 2, 0.0f);

    // Step up smoothly to 24 ms (1152 frames) and run 30 seconds
    resampler.set_target_fill_frames(1152.0);
    EXPECT(std::fabs(resampler.target_fill_frames() - 1152.0) < 1e-6);
    for (int i = 0; i < 15000; ++i) {
        EXPECT(ring.push(in_blk.data(), in_blk.size()) == in_blk.size());
        EXPECT(resampler.process(ring, out_blk.data(), kBlock) == kBlock);
    }
    EXPECT(resampler.underruns() == 0);
    EXPECT(ring.overrun_count() == 0);
    EXPECT(std::fabs(resampler.last_fill_frames() - 1152.0) <= 20.0);

    // Step back down smoothly to 16 ms (768 frames) and run 30 seconds
    resampler.set_target_fill_frames(768.0);
    for (int i = 0; i < 15000; ++i) {
        EXPECT(ring.push(in_blk.data(), in_blk.size()) == in_blk.size());
        EXPECT(resampler.process(ring, out_blk.data(), kBlock) == kBlock);
    }
    EXPECT(resampler.underruns() == 0);
    EXPECT(ring.overrun_count() == 0);
    EXPECT(std::fabs(resampler.last_fill_frames() - 768.0) <= 20.0);

    return true;
}

bool test_drift_resampler_384k_bursty_wasapi() {
    constexpr uint32_t kRate = 384000;
    constexpr size_t kOutBlockFrames = 384;     // 1 ms USB microframe service block
    constexpr size_t kBurstFrames = 3840;       // 10 ms shared-mode WASAPI capture burst
    constexpr size_t kTargetFrames = 11520;     // 30 ms target fill

    echoa::SpscRing<float> ring(65536 * 2);  // stereo float samples
    echoa::ResamplerConfig cfg{};
    cfg.sample_rate = static_cast<double>(kRate);
    cfg.target_fill_frames = static_cast<double>(kTargetFrames);
    cfg.max_trim_ppm = 500.0;

    echoa::DriftResampler resampler(cfg);

    // Prefill to target_fill_frames so startup begins centered while 10 ms bursts arrive every 10 ms.
    const size_t prefill_frames = kTargetFrames;
    std::vector<float> prefill(prefill_frames * 2, 0.0f);
    for (size_t f = 0; f < prefill_frames; ++f) {
        const float v = std::sin(2.0f * 3.14159265f * 1000.0f * static_cast<float>(f) / static_cast<float>(kRate));
        prefill[2 * f] = v;
        prefill[2 * f + 1] = -v;
    }
    EXPECT(ring.push(prefill.data(), prefill.size()) == prefill.size());

    std::vector<float> burst(kBurstFrames * 2, 0.0f);
    std::vector<float> out_blk(kOutBlockFrames * 2, 0.0f);

    double max_abs_ppm = 0.0;
    double steady_max_abs_ppm = 0.0;
    int max_ms = -1;
    uint64_t sample_idx = prefill_frames;
    for (int ms = 0; ms < 25000; ++ms) {
        if ((ms % 10) == 5) {
            for (size_t f = 0; f < kBurstFrames; ++f) {
                const float v = std::sin(2.0f * 3.14159265f * 1000.0f *
                                         static_cast<float>(sample_idx++) / static_cast<float>(kRate));
                burst[2 * f] = v;
                burst[2 * f + 1] = -v;
            }
            EXPECT(ring.push(burst.data(), burst.size()) == burst.size());
        }
        EXPECT(resampler.process(ring, out_blk.data(), kOutBlockFrames) == kOutBlockFrames);
        const double abs_ppm = std::fabs(resampler.current_ppm());
        if (abs_ppm > max_abs_ppm) {
            max_abs_ppm = abs_ppm;
            max_ms = ms;
        }
        if (ms >= 20000) {
            steady_max_abs_ppm = std::max(steady_max_abs_ppm, abs_ppm);
        }
    }

    std::cout << "[INFO] 384 kHz burst test: max_abs_ppm=" << max_abs_ppm
              << " (at ms=" << max_ms << "), steady_20s_to_25s_max=" << steady_max_abs_ppm << "\n";
    EXPECT(resampler.underruns() == 0);
    EXPECT(ring.overrun_count() == 0);
    EXPECT(max_abs_ppm < 450.0);         // Never bangs +/-500 ppm rails even during startup sawtooth transient
    EXPECT(steady_max_abs_ppm < 40.0);   // Settles to calm <40 ppm despite continuous 10 ms bursts at 384 kHz
    return true;
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);

    if (!test_spsc_ring()) return 1;
    if (!test_drift_resampler()) return 1;
    if (!test_drift_resampler_384k_bursty_wasapi()) return 1;
    if (!test_pack_pcm()) return 1;
    if (!test_wasapi_list_devices()) return 1;
    if (!test_windows_volume_monitor()) return 1;
    if (!test_adaptive_buffer_and_seamless_target()) return 1;

    std::cout << "[PASS] All audio-dsp unit tests passed.\n";
    return 0;
}
