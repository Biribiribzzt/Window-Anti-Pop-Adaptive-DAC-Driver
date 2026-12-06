#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "drift_resampler.hpp"
#include "spsc_ring.hpp"
#include "uac2_descriptors.hpp"
#include "wasapi_capture.hpp"
#include "winusb_uac2.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;

std::atomic<bool> g_running{true};

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_running.store(false, std::memory_order_release);
            return TRUE;
        default:
            return FALSE;
    }
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

bool parse_hex_u16(const std::string& text, uint16_t& out) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    unsigned long val = std::strtoul(text.c_str(), &end, 16);
    if (end == text.c_str() || *end != '\0' || val > 0xFFFFUL) {
        return false;
    }
    out = static_cast<uint16_t>(val);
    return true;
}

bool parse_u32(const std::string& text, uint32_t& out) {
    if (text.empty() || text[0] == '-') {
        return false;
    }
    char* end = nullptr;
    unsigned long long val = std::strtoull(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0' || val > 0xFFFFFFFFULL) {
        return false;
    }
    out = static_cast<uint32_t>(val);
    return true;
}

bool parse_double(const std::string& text, double& out) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    double val = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0' || !std::isfinite(val)) {
        return false;
    }
    out = val;
    return true;
}

const char* sync_type_name(echoa::Uac2SyncType sync_type) {
    switch (sync_type) {
        case echoa::Uac2SyncType::None: return "None";
        case echoa::Uac2SyncType::Async: return "Async";
        case echoa::Uac2SyncType::Adaptive: return "Adaptive";
        case echoa::Uac2SyncType::Sync: return "Sync";
        default: return "Unknown";
    }
}

std::string format_hex4(uint16_t v) {
    std::ostringstream oss;
    oss << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << v;
    return oss.str();
}

void print_usage(const char* prog) {
    std::cout
        << "Moondrop Echo-A User-Mode UAC2 Driver (Path A / WinUSB)\n"
        << "Usage:\n"
        << "  " << prog << " --help\n"
        << "  " << prog << " --inspect [--vid 3302] [--pid 12C5]\n"
        << "  " << prog << " --test-tone [--vid 3302] [--pid 12C5] [--rate 48000] [--buffer-ms 16] [--urb-ms 2] [--freq 440] [--gain-db -12]\n"
        << "  " << prog << " --run [--input \"CABLE Output\"] [--vid 3302] [--pid 12C5] [--rate 48000] [--buffer-ms 16] [--urb-ms 2] [--volume-db 0] [--adaptive] [--no-volume-sync]\n\n"
        << "Modes:\n"
        << "  --help            Show this usage text.\n"
        << "  --inspect         Inspect USB UAC2 descriptors (even on usbaudio2.sys) and list WASAPI endpoints.\n"
        << "  --test-tone       Stream a phase-continuous stereo sine wave directly over libusbK/WinUSB.\n"
        << "  --run             Capture from WASAPI (e.g. VB-Cable) and stream via PI drift-resampler to libusbK/WinUSB.\n\n"
        << "Options:\n"
        << "  --vid <hex>       USB Vendor ID (default: 3302).\n"
        << "  --pid <hex>       USB Product ID (default: 12C5).\n"
        << "  --rate <hz>       Target sample rate in Hz (default: 48000).\n"
        << "  --buffer-ms <ms>  Target ring / ISO pipeline buffer in ms (default: 16).\n"
        << "  --urb-ms <ms>     Per-URB duration in ms (default: 2).\n"
        << "  --freq <hz>       Test-tone frequency in Hz (default: 440).\n"
        << "  --gain-db <db>    Test-tone amplitude in dBFS (default: -12).\n"
        << "  --input <substr>  WASAPI capture/loopback endpoint substring (default: \"CABLE Output\").\n"
        << "  --volume-db <db>  Output volume in dB for UAC2 Feature Unit (default: 0).\n"
        << "  --adaptive        Seamlessly adapt SPSC ring target (16->24->32->48 ms) on underruns.\n"
        << "  --no-volume-sync  Disable real-time Windows endpoint volume/mute sync in --run mode.\n";
}

enum class RunMode {
    None,
    Help,
    Inspect,
    TestTone,
    Run
};

struct CliOptions {
    RunMode mode = RunMode::None;
    uint16_t vid = 0x3302;
    uint16_t pid = 0x12C5;
    uint32_t rate = 48000;
    uint32_t buffer_ms = 16;
    uint32_t urb_ms = 2;
    double freq = 440.0;
    double gain_db = -12.0;
    double volume_db = 0.0;
    bool volume_sync = true;
    bool adaptive = false;
    std::string input = "CABLE Output";
};

bool parse_cli(int argc, char** argv, CliOptions& opts, std::string& err) {
    if (argc <= 1) {
        opts.mode = RunMode::Help;
        return true;
    }

    auto set_mode = [&](RunMode m) -> bool {
        if (opts.mode != RunMode::None && opts.mode != m) {
            err = "Multiple conflicting mode flags specified.";
            return false;
        }
        opts.mode = m;
        return true;
    };

    auto need_value = [&](int& i, const std::string& flag, std::string& val) -> bool {
        if (i + 1 >= argc) {
            err = "Missing value for flag: " + flag;
            return false;
        }
        val = argv[++i];
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::string val;

        if (arg == "--help" || arg == "-h") {
            if (!set_mode(RunMode::Help)) return false;
        } else if (arg == "--inspect") {
            if (!set_mode(RunMode::Inspect)) return false;
        } else if (arg == "--test-tone") {
            if (!set_mode(RunMode::TestTone)) return false;
        } else if (arg == "--run") {
            if (!set_mode(RunMode::Run)) return false;
        } else if (arg == "--vid") {
            if (!need_value(i, arg, val) || !parse_hex_u16(val, opts.vid)) {
                if (err.empty()) err = "Invalid hex value for --vid: " + val;
                return false;
            }
        } else if (arg == "--pid") {
            if (!need_value(i, arg, val) || !parse_hex_u16(val, opts.pid)) {
                if (err.empty()) err = "Invalid hex value for --pid: " + val;
                return false;
            }
        } else if (arg == "--rate") {
            if (!need_value(i, arg, val) || !parse_u32(val, opts.rate) || opts.rate == 0) {
                if (err.empty()) err = "Invalid value for --rate: " + val;
                return false;
            }
        } else if (arg == "--buffer-ms") {
            if (!need_value(i, arg, val) || !parse_u32(val, opts.buffer_ms) || opts.buffer_ms == 0) {
                if (err.empty()) err = "Invalid value for --buffer-ms: " + val;
                return false;
            }
        } else if (arg == "--urb-ms") {
            if (!need_value(i, arg, val) || !parse_u32(val, opts.urb_ms) || opts.urb_ms == 0) {
                if (err.empty()) err = "Invalid value for --urb-ms: " + val;
                return false;
            }
        } else if (arg == "--freq") {
            if (!need_value(i, arg, val) || !parse_double(val, opts.freq) || opts.freq <= 0.0) {
                if (err.empty()) err = "Invalid value for --freq: " + val;
                return false;
            }
        } else if (arg == "--gain-db") {
            if (!need_value(i, arg, val) || !parse_double(val, opts.gain_db)) {
                if (err.empty()) err = "Invalid value for --gain-db: " + val;
                return false;
            }
        } else if (arg == "--volume-db") {
            if (!need_value(i, arg, val) || !parse_double(val, opts.volume_db)) {
                if (err.empty()) err = "Invalid value for --volume-db: " + val;
                return false;
            }
        } else if (arg == "--input") {
            if (!need_value(i, arg, opts.input)) {
                return false;
            }
        } else if (arg == "--adaptive") {
            opts.adaptive = true;
        } else if (arg == "--no-volume-sync") {
            opts.volume_sync = false;
        } else {
            err = "Unknown argument: " + arg;
            return false;
        }
    }

    if (opts.mode == RunMode::None) {
        err = "No mode specified. Use --help, --inspect, --test-tone, or --run.";
        return false;
    }

    return true;
}

int run_inspect(const CliOptions& opts) {
    std::cout << "=== USB UAC2 Descriptor Inspection (VID_" << format_hex4(opts.vid)
              << "&PID_" << format_hex4(opts.pid) << ") ===\n";

    std::vector<uint8_t> raw_cfg;
    echoa::Uac2Topology topo;
    std::string err;

    if (echoa::inspect_usb_device_descriptors(opts.vid, opts.pid, raw_cfg, topo, err)) {
        std::cout << "Status: USB device found (" << raw_cfg.size() << " bytes configuration descriptor)\n";
        std::string summary = topo.summary();
        if (!summary.empty()) {
            std::cout << summary << "\n";
        }
        if (!topo.playback_alts.empty()) {
            std::cout << "Parsed Playback Alt Settings (" << topo.playback_alts.size() << "):\n";
            for (const auto& alt : topo.playback_alts) {
                std::cout << "  - IF=" << static_cast<int>(alt.interface_num)
                          << " Alt=" << static_cast<int>(alt.alt_setting)
                          << " EpOut=0x" << std::hex << std::setw(2) << std::setfill('0')
                          << static_cast<int>(alt.ep_out_addr) << std::dec
                          << " MaxPkt=" << alt.max_packet_size
                          << " bInterval=" << static_cast<int>(alt.b_interval)
                          << " Sync=" << sync_type_name(alt.sync_type)
                          << " EpFb=0x" << std::hex << std::setw(2) << std::setfill('0')
                          << static_cast<int>(alt.ep_fb_addr) << std::dec
                          << " " << static_cast<int>(alt.bit_resolution) << "-bit/"
                          << static_cast<int>(alt.subslot_size) << "B "
                          << static_cast<int>(alt.channels) << "ch\n";
            }
        }
    } else {
        std::cout << "Status: Unavailable (" << (err.empty() ? "device not found" : err) << ")\n"
                  << "Note: If Echo-A is unplugged, plug it in and re-run --inspect.\n"
                  << "      If it is plugged in on usbaudio2.sys or WinUSB, verify VID/PID or run scripts/setup_winusb.ps1.\n";
    }

    std::cout << "\n=== WASAPI Audio Endpoints ===\n";
    auto devices = echoa::WasapiCapture::list_devices();
    if (devices.empty()) {
        std::cout << "No active WASAPI audio endpoints found.\n";
        return 0;
    }

    bool found_cable = false;
    std::cout << "Capture Endpoints:\n";
    for (const auto& d : devices) {
        if (!d.is_capture) continue;
        std::string name_utf8 = wide_to_utf8(d.name);
        if (name_utf8.find("CABLE Output") != std::string::npos) {
            found_cable = true;
        }
        std::cout << "  [Capture] " << name_utf8 << "\n";
    }

    std::cout << "Render Endpoints:\n";
    for (const auto& d : devices) {
        if (d.is_capture) continue;
        std::cout << "  [Render]  " << wide_to_utf8(d.name) << "\n";
    }

    if (!found_cable) {
        std::cout << "\nTip: VB-Audio Virtual Cable (\"CABLE Output\") was not detected among capture endpoints.\n"
                  << "     Install VB-CABLE and set \"CABLE Input\" as default playback before using --run.\n";
    }

    return 0;
}

int run_test_tone(const CliOptions& opts) {
    echoa::IsoStreamConfig cfg;
    cfg.vid = opts.vid;
    cfg.pid = opts.pid;
    cfg.sample_rate = opts.rate;
    cfg.buffer_ms = opts.buffer_ms;
    cfg.urb_ms = opts.urb_ms;
    cfg.volume_db = 0.0f;

    echoa::WinUsbUac2Streamer streamer;
    std::string err;
    if (!streamer.open(cfg, err)) {
        std::cerr << "[error] Failed to open WinUSB UAC2 device (VID_" << format_hex4(opts.vid)
                  << "&PID_" << format_hex4(opts.pid) << "): " << err << "\n"
                  << "Hint: Run scripts\\setup_winusb.ps1 and bind libusbK (v3.1.0.0) to MI_00 ONLY via Zadig.\n";
        return 1;
    }

    std::cout << "Opened UAC2 device (backend=" << streamer.backend_name() << "):\n"
              << streamer.topology().summary() << "\n";
    if (!streamer.backend_warning().empty()) {
        std::cout << "[warn] " << streamer.backend_warning() << "\n";
    }
    std::cout << "Streaming " << opts.freq << " Hz stereo sine @ " << opts.rate << " Hz, "
              << opts.gain_db << " dBFS, buffer=" << opts.buffer_ms << " ms, urb=" << opts.urb_ms
              << " ms. Press Ctrl+C to stop.\n";

    const double amp = std::pow(10.0, std::min(opts.gain_db, 0.0) / 20.0);
    const double phase_inc = kTwoPi * opts.freq / static_cast<double>(opts.rate);
    double phase = 0.0;

    g_running.store(true, std::memory_order_release);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    echoa::AudioFillCallback cb = [amp, phase_inc, &phase](float* stereo_out, size_t frames, double feedback_ratio) {
        (void)feedback_ratio;
        for (size_t i = 0; i < frames; ++i) {
            float s = static_cast<float>(amp * std::sin(phase));
            stereo_out[i * 2] = s;
            stereo_out[i * 2 + 1] = s;
            phase += phase_inc;
            if (phase >= kTwoPi) {
                phase -= kTwoPi;
            }
        }
    };

    if (!streamer.start(cb, err)) {
        std::cerr << "[error] Failed to start ISO streaming: " << err << "\n";
        streamer.close();
        return 1;
    }

    auto next_print = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (g_running.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        auto now = std::chrono::steady_clock::now();
        if (now >= next_print) {
            echoa::IsoStats st = streamer.stats();
            std::cout << std::fixed << std::setprecision(2)
                      << "[tone] urbs=" << st.urbs_completed << "/" << st.urbs_submitted
                      << " iso_err=" << st.iso_errors
                      << " underruns=" << st.underruns
                      << " max_urb_ms=" << st.max_completion_ms
                      << " fb_hz=" << std::setprecision(1) << st.feedback_hz << "\n";
            next_print = now + std::chrono::seconds(1);
        }
    }

    std::cout << "\nStopping test-tone...\n";
    streamer.stop();
    echoa::IsoStats final_st = streamer.stats();
    streamer.close();

    std::cout << "[summary] urbs=" << final_st.urbs_completed << "/" << final_st.urbs_submitted
              << " iso_err=" << final_st.iso_errors
              << " underruns=" << final_st.underruns
              << " max_urb_ms=" << std::fixed << std::setprecision(2) << final_st.max_completion_ms << "\n";
    return 0;
}

int run_bridge(const CliOptions& opts) {
    echoa::AdaptiveBufferController adaptive_ctrl;
    uint32_t active_target_ms = opts.adaptive ? adaptive_ctrl.current_ms() : opts.buffer_ms;
    const uint32_t usb_buf_ms = opts.adaptive ? 24U : opts.buffer_ms;
    const uint32_t effective_urb_ms = opts.adaptive ? 4U : opts.urb_ms;

    echoa::IsoStreamConfig iso_cfg;
    iso_cfg.vid = opts.vid;
    iso_cfg.pid = opts.pid;
    iso_cfg.sample_rate = opts.rate;
    iso_cfg.buffer_ms = usb_buf_ms;
    iso_cfg.urb_ms = effective_urb_ms;
    iso_cfg.volume_db = static_cast<float>(opts.volume_db);

    echoa::WinUsbUac2Streamer streamer;
    std::string err;
    if (!streamer.open(iso_cfg, err)) {
        std::cerr << "[error] Failed to open WinUSB UAC2 device (VID_" << format_hex4(opts.vid)
                  << "&PID_" << format_hex4(opts.pid) << "): " << err << "\n"
                  << "Hint: Run scripts\\setup_winusb.ps1 and bind libusbK (v3.1.0.0) to MI_00 ONLY via Zadig.\n";
        return 1;
    }

    const size_t usb_prequeue_urbs = std::max<size_t>(4u, usb_buf_ms / std::max<uint32_t>(1u, effective_urb_ms));
    const size_t usb_prequeue_frames =
        usb_prequeue_urbs * static_cast<size_t>((static_cast<uint64_t>(opts.rate) * effective_urb_ms) / 1000u);
    const uint32_t max_ring_ms =
        opts.adaptive ? std::max<uint32_t>(opts.buffer_ms, adaptive_ctrl.max_ms()) : opts.buffer_ms;
    const double max_fill_frames = static_cast<double>(max_ring_ms) * static_cast<double>(opts.rate) / 1000.0;

    // Target stereo frames for the active buffer_ms, and ring capacity >= 4x max_fill_frames + prequeue.
    const double target_fill_frames = static_cast<double>(active_target_ms) * static_cast<double>(opts.rate) / 1000.0;
    const size_t min_ring_samples = std::max<size_t>(
        4096,
        (usb_prequeue_frames + static_cast<size_t>(std::ceil(max_fill_frames))) * 4ULL * 2ULL
    );
    echoa::SpscRing<float> ring(min_ring_samples);

    echoa::ResamplerConfig r_cfg;
    r_cfg.target_fill_frames = target_fill_frames;
    r_cfg.sample_rate = static_cast<double>(opts.rate);
    echoa::DriftResampler resampler(r_cfg);

    echoa::WasapiCapture capture;
    std::wstring input_w = utf8_to_wide(opts.input);
    if (!capture.start(input_w, opts.rate, ring, err)) {
        std::cerr << "[error] Failed to start WASAPI capture for \"" << opts.input << "\": " << err << "\n"
                  << "Hint: Run --inspect to view available WASAPI endpoints.\n";
        streamer.close();
        return 1;
    }

    echoa::WindowsVolumeMonitor vol_monitor;
    bool vol_sync_active = opts.volume_sync;
    if (vol_sync_active) {
        std::string vol_err;
        if (!vol_monitor.start(input_w, vol_err)) {
            std::cerr << "[warn] Windows volume monitor failed to start (" << vol_err
                      << "); continuing with fixed unity gain.\n";
            vol_sync_active = false;
        }
    }

    auto cap_info = capture.stats();
    std::cout << "Opened UAC2 device (backend=" << streamer.backend_name() << "):\n"
              << streamer.topology().summary() << "\n";
    if (!streamer.backend_warning().empty()) {
        std::cout << "[warn] " << streamer.backend_warning() << "\n";
    }
    std::cout << "WASAPI input: \"" << wide_to_utf8(cap_info.active_device_name) << "\" ("
              << cap_info.sample_rate << " Hz, " << cap_info.channels << " ch)\n";
    std::cout << "Volume sync: " << (vol_sync_active ? "enabled (tracking Windows endpoint)" : "disabled (fixed)") << "\n";
    std::cout << "Ring capacity: " << ring.capacity() << " samples ("
              << (ring.capacity() / 2) << " frames), target fill=" << std::fixed << std::setprecision(1)
              << target_fill_frames << " frames (" << active_target_ms << " ms"
              << (opts.adaptive ? ", Adaptive 16-48 ms" : "") << "). Press Ctrl+C to stop.\n";

    g_running.store(true, std::memory_order_release);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    // Pre-fill ring to cover initial USB pre-queue + target_fill_frames (bounded wait) before starting ISO stream.
    const size_t prefill_samples = (usb_prequeue_frames + static_cast<size_t>(target_fill_frames)) * 2ULL;
    auto prefill_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    while (g_running.load(std::memory_order_acquire) &&
           ring.available_read() < prefill_samples &&
           std::chrono::steady_clock::now() < prefill_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const float gain_alpha = 1.0f - std::exp(-1.0f / (0.010f * static_cast<float>(opts.rate)));
    float smoothed_gain = vol_sync_active ? vol_monitor.linear_gain() : 1.0f;

    echoa::AudioFillCallback cb = [&ring, &resampler, &vol_monitor, vol_sync_active, gain_alpha, &smoothed_gain](
                                      float* stereo_out, size_t frames, double feedback_ratio) {
        resampler.process(ring, stereo_out, frames, feedback_ratio);
        if (vol_sync_active) {
            const float target_gain = vol_monitor.linear_gain();
            for (size_t i = 0; i < frames; ++i) {
                smoothed_gain += gain_alpha * (target_gain - smoothed_gain);
                stereo_out[i * 2] *= smoothed_gain;
                stereo_out[i * 2 + 1] *= smoothed_gain;
            }
        }
    };

    if (!streamer.start(cb, err)) {
        std::cerr << "[error] Failed to start ISO streaming: " << err << "\n";
        capture.stop();
        if (vol_sync_active) {
            vol_monitor.stop();
        }
        streamer.close();
        return 1;
    }

    const auto start_tp = std::chrono::steady_clock::now();
    auto next_print = start_tp + std::chrono::seconds(1);
    while (g_running.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        auto now = std::chrono::steady_clock::now();
        if (now >= next_print) {
            echoa::IsoStats st = streamer.stats();
            echoa::WasapiStats wst = capture.stats();
            double fill_frames = resampler.last_fill_frames();
            double fill_ms = (fill_frames * 1000.0) / static_cast<double>(opts.rate);
            double drift_ppm = resampler.current_ppm();
            uint64_t total_underruns = st.underruns + resampler.underruns();

            if (opts.adaptive) {
                const double elapsed_sec = std::chrono::duration<double>(now - start_tp).count();
                uint32_t next_ms = active_target_ms;
                if (adaptive_ctrl.update(total_underruns, elapsed_sec, next_ms)) {
                    active_target_ms = next_ms;
                    resampler.set_target_fill_frames(
                        static_cast<double>(next_ms) * static_cast<double>(opts.rate) / 1000.0);
                    std::cout << "[adaptive] SPSC ring target -> " << next_ms << " ms (seamless)\n";
                }
            }

            std::string vol_label = "fixed";
            if (vol_sync_active) {
                echoa::VolumeState vst = vol_monitor.state();
                if (vst.muted) {
                    vol_label = "MUTE";
                } else {
                    int pct = static_cast<int>(std::lround(std::clamp(vst.scalar, 0.0f, 1.0f) * 100.0f));
                    vol_label = std::to_string(pct) + "%";
                }
            }

            std::cout << std::fixed
                      << "[run] fill_ms=" << std::setprecision(2) << fill_ms
                      << " drift_ppm=" << std::showpos << std::setprecision(1) << drift_ppm << std::noshowpos
                      << " urbs=" << st.urbs_completed << "/" << st.urbs_submitted
                      << " iso_err=" << st.iso_errors
                      << " underruns=" << total_underruns
                      << " max_urb_ms=" << std::setprecision(2) << st.max_completion_ms
                      << " fb_hz=" << std::setprecision(1) << st.feedback_hz
                      << " cap_glitches=" << wst.glitches
                      << " vol=" << vol_label << "\n";
            next_print = now + std::chrono::seconds(1);
        }
    }

    std::cout << "\nShutting down...\n";
    streamer.stop();
    capture.stop();
    if (vol_sync_active) {
        vol_monitor.stop();
    }

    echoa::IsoStats final_iso = streamer.stats();
    echoa::WasapiStats final_wasapi = capture.stats();
    streamer.close();

    std::cout << "[summary] frames_captured=" << final_wasapi.frames_captured
              << " glitches=" << final_wasapi.glitches
              << " urbs=" << final_iso.urbs_completed << "/" << final_iso.urbs_submitted
              << " iso_err=" << final_iso.iso_errors
              << " underruns=" << (final_iso.underruns + resampler.underruns())
              << " overruns=" << ring.overrun_count()
              << " max_urb_ms=" << std::fixed << std::setprecision(2) << final_iso.max_completion_ms << "\n";
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);

    CliOptions opts;
    std::string err;
    if (!parse_cli(argc, argv, opts, err)) {
        std::cerr << "[error] " << err << "\n\n";
        print_usage(argv[0]);
        return 1;
    }

    switch (opts.mode) {
        case RunMode::Help:
            print_usage(argv[0]);
            return 0;
        case RunMode::Inspect:
            return run_inspect(opts);
        case RunMode::TestTone:
            return run_test_tone(opts);
        case RunMode::Run:
            return run_bridge(opts);
        default:
            print_usage(argv[0]);
            return 1;
    }
}
