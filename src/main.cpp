#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "cable_health.hpp"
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
#include <cstring>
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

bool parse_mi(const std::string& text, int16_t& out) {
    if (text.empty()) {
        return false;
    }
    if (text == "-1" || text == "auto") {
        out = -1;
        return true;
    }
    char* end = nullptr;
    long val = std::strtol(text.c_str(), &end, 0);
    if (end == text.c_str() || *end != '\0' || val < 0 || val > 255) {
        return false;
    }
    out = static_cast<int16_t>(val);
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
        << "Window Anti-Pop Adaptive DAC Driver CLI (Universal UAC2 / libusbK & WinUSB)\n"
        << "Usage:\n"
        << "  " << prog << " --help\n"
        << "  " << prog << " --list-dacs\n"
        << "  " << prog << " --inspect [--vid XXXX --pid YYYY]\n"
        << "  " << prog << " --disable-usb-suspend\n"
        << "  " << prog << " --test-tone [--vid XXXX --pid YYYY] [--mi -1] [--rate 48000] [--buffer-ms 16] [--urb-ms 2] [--freq 440] [--gain-db -12]\n"
        << "  " << prog << " --run [--input \"CABLE Output\"] [--vid XXXX --pid YYYY] [--mi -1] [--rate 48000] [--buffer-ms 16] [--urb-ms 2] [--volume-db 0] [--adaptive] [--no-volume-sync]\n\n"
        << "Modes:\n"
        << "  --help                 Show this usage text.\n"
        << "  --list-dacs            Auto-discover all connected UAC2 USB DACs, their interface & current driver.\n"
        << "  --inspect              Inspect USB UAC2 descriptors, WASAPI endpoints, VB-Cable & USB power health.\n"
        << "  --disable-usb-suspend  Disable Windows USB Selective Suspend (AC + DC) on the active power plan.\n"
        << "  --test-tone            Stream a phase-continuous stereo sine wave directly over libusbK/WinUSB.\n"
        << "  --run                  Capture from WASAPI (e.g. VB-Cable) and stream via PI drift-resampler.\n\n"
        << "Options:\n"
        << "  --vid <hex>       USB Vendor ID (default: auto-pick first bound UAC2 DAC if omitted).\n"
        << "  --pid <hex>       USB Product ID (default: auto-pick first bound UAC2 DAC if omitted).\n"
        << "  --mi <int>        USB composite interface index (-1 = auto, 0 = MI_00, etc.).\n"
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
    ListDacs,
    Inspect,
    DisableUsbSuspend,
    TestTone,
    Run
};

void disable_process_power_throttling() {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) {
        return;
    }
    struct ProcessPowerThrottlingStateLocal {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    };
    using FnSetProcessInformation = BOOL (WINAPI*)(HANDLE, int, PVOID, ULONG);
    FnSetProcessInformation fn = nullptr;
    FARPROC sym = GetProcAddress(k32, "SetProcessInformation");
    if (!sym) {
        return;
    }
    std::memcpy(&fn, &sym, sizeof(fn));

    ProcessPowerThrottlingStateLocal state{1u, 0x1u | 0x4u, 0u};
    if (!fn(GetCurrentProcess(), 4, &state, sizeof(state))) {
        state.ControlMask = 0x1u;
        fn(GetCurrentProcess(), 4, &state, sizeof(state));
    }
}

class TimerResolutionGuard {
public:
    explicit TimerResolutionGuard(UINT period_ms = 1) {
        winmm_ = LoadLibraryW(L"winmm.dll");
        if (!winmm_) {
            return;
        }
        using FnTimePeriod = UINT (WINAPI*)(UINT);
        FnTimePeriod begin_fn = nullptr;
        FARPROC s1 = GetProcAddress(winmm_, "timeBeginPeriod");
        FARPROC s2 = GetProcAddress(winmm_, "timeEndPeriod");
        if (s1 && s2) {
            std::memcpy(&begin_fn, &s1, sizeof(begin_fn));
            std::memcpy(&end_fn_, &s2, sizeof(end_fn_));
            if (begin_fn(period_ms) == 0) {
                period_ms_ = period_ms;
                active_ = true;
            }
        }
    }

    ~TimerResolutionGuard() {
        if (active_ && end_fn_) {
            end_fn_(period_ms_);
        }
        if (winmm_) {
            FreeLibrary(winmm_);
            winmm_ = nullptr;
        }
    }

    TimerResolutionGuard(const TimerResolutionGuard&) = delete;
    TimerResolutionGuard& operator=(const TimerResolutionGuard&) = delete;

private:
    HMODULE winmm_ = nullptr;
    UINT (WINAPI* end_fn_)(UINT) = nullptr;
    UINT period_ms_ = 0;
    bool active_ = false;
};

struct CliOptions {
    RunMode mode = RunMode::None;
    uint16_t vid = 0;
    uint16_t pid = 0;
    int16_t mi = -1;
    bool explicit_vid_pid = false;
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

    bool got_vid = false;
    bool got_pid = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::string val;

        if (arg == "--help" || arg == "-h") {
            if (!set_mode(RunMode::Help)) return false;
        } else if (arg == "--list-dacs") {
            if (!set_mode(RunMode::ListDacs)) return false;
        } else if (arg == "--inspect") {
            if (!set_mode(RunMode::Inspect)) return false;
        } else if (arg == "--disable-usb-suspend") {
            if (!set_mode(RunMode::DisableUsbSuspend)) return false;
        } else if (arg == "--test-tone") {
            if (!set_mode(RunMode::TestTone)) return false;
        } else if (arg == "--run") {
            if (!set_mode(RunMode::Run)) return false;
        } else if (arg == "--vid") {
            if (!need_value(i, arg, val) || !parse_hex_u16(val, opts.vid)) {
                if (err.empty()) err = "Invalid hex value for --vid: " + val;
                return false;
            }
            got_vid = true;
        } else if (arg == "--pid") {
            if (!need_value(i, arg, val) || !parse_hex_u16(val, opts.pid)) {
                if (err.empty()) err = "Invalid hex value for --pid: " + val;
                return false;
            }
            got_pid = true;
        } else if (arg == "--mi") {
            if (!need_value(i, arg, val) || !parse_mi(val, opts.mi)) {
                if (err.empty()) err = "Invalid value for --mi: " + val;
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

    if (got_vid != got_pid) {
        err = "Specify both --vid and --pid together, or omit both to auto-discover connected UAC2 DACs.";
        return false;
    }
    opts.explicit_vid_pid = (got_vid && got_pid);

    if (opts.mode == RunMode::None) {
        err = "No mode specified. Use --help, --list-dacs, --inspect, --test-tone, or --run.";
        return false;
    }

    return true;
}

void resolve_target_dac_if_auto(CliOptions& opts) {
    if (opts.explicit_vid_pid) {
        return;
    }
    std::string err;
    auto devs = echoa::discover_uac2_devices(err);
    for (const auto& d : devs) {
        if (d.is_bound_ready()) {
            opts.vid = d.vid;
            opts.pid = d.pid;
            if (opts.mi < 0) opts.mi = d.mi;
            return;
        }
    }
    if (!devs.empty()) {
        opts.vid = devs.front().vid;
        opts.pid = devs.front().pid;
        if (opts.mi < 0) opts.mi = devs.front().mi;
        return;
    }
    opts.vid = 0x3302;
    opts.pid = 0x12C5;
}

void print_topology_detail(const echoa::Uac2Topology& topo) {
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
}

int run_list_dacs() {
    std::string err;
    auto devs = echoa::discover_uac2_devices(err);
    std::cout << "=== Discovered USB Audio Class 2.0 (UAC2) DACs ===\n";
    if (!err.empty()) {
        std::cerr << "[warn] " << err << "\n";
    }
    if (devs.empty()) {
        std::cout << "No UAC2 playback DACs found. Plug in your DAC via USB and re-run.\n";
        return 0;
    }
    for (size_t i = 0; i < devs.size(); ++i) {
        const auto& d = devs[i];
        std::string sync = "Unknown";
        if (!d.topology.playback_alts.empty()) {
            sync = sync_type_name(d.topology.playback_alts.front().sync_type);
        }
        std::cout << "[" << i << "] " << d.display_name()
                  << " | VID:PID=" << d.vid_pid_hex()
                  << " | Interface=" << d.interface_label()
                  << " | Service=" << (d.current_service.empty() ? "none" : d.current_service)
                  << " | Sync=" << sync
                  << " | Ready=" << (d.is_bound_ready() ? "yes" : "no (bind libusbK)")
                  << "\n";
        if (!d.instance_id.empty()) {
            std::cout << "    InstanceId=" << d.instance_id
                      << (d.driver_inf.empty() ? "" : (" INF=" + d.driver_inf)) << "\n";
        }
    }
    return 0;
}

int run_inspect(const CliOptions& opts) {
    if (opts.explicit_vid_pid) {
        std::cout << "=== USB UAC2 Descriptor Inspection (VID_" << format_hex4(opts.vid)
                  << "&PID_" << format_hex4(opts.pid) << ") ===\n";

        std::vector<uint8_t> raw_cfg;
        echoa::Uac2Topology topo;
        std::string err;

        if (echoa::inspect_usb_device_descriptors(opts.vid, opts.pid, raw_cfg, topo, err)) {
            std::cout << "Status: USB device found (" << raw_cfg.size() << " bytes configuration descriptor)\n";
            print_topology_detail(topo);
        } else {
            std::cout << "Status: Unavailable (" << (err.empty() ? "device not found" : err) << ")\n";
        }
    } else {
        std::string disc_err;
        auto devs = echoa::discover_uac2_devices(disc_err);
        std::cout << "=== Discovered USB UAC2 Devices (" << devs.size() << ") ===\n";
        if (!disc_err.empty()) {
            std::cout << "[warn] " << disc_err << "\n";
        }
        if (devs.empty()) {
            std::cout << "No UAC2 playback DACs found. Plug in your DAC and re-run --inspect.\n";
        } else {
            for (size_t i = 0; i < devs.size(); ++i) {
                const auto& d = devs[i];
                std::cout << "\n[" << i << "] " << d.display_name()
                          << " (" << d.vid_pid_hex() << ", " << d.interface_label()
                          << ", service=" << (d.current_service.empty() ? "none" : d.current_service) << ")\n";
                print_topology_detail(d.topology);
            }
        }
    }

    std::cout << "\n=== Virtual Audio Cable Health ===\n";
    auto health = echoa::inspect_virtual_cables();
    std::cout << "Default Playback: " << (health.default_playback_name.empty() ? "(Unknown)" : health.default_playback_name) << "\n"
              << "Normal VB-Cable : " << health.normal_cable.detail << "\n"
              << "Hi-Fi Cable     : " << health.hifi_cable.detail << "\n";
    for (const auto& w : health.warnings) {
        std::cout << "  [Action] " << w << "\n";
    }

    std::cout << "\n=== USB Power Management ===\n";
    auto usb_pwr = echoa::query_usb_selective_suspend();
    std::cout << "USB Selective Suspend: " << usb_pwr.detail << "\n";

    std::cout << "\n=== WASAPI Audio Endpoints ===\n";
    auto devices = echoa::WasapiCapture::list_devices();
    if (devices.empty()) {
        std::cout << "No active WASAPI audio endpoints found.\n";
        return 0;
    }

    std::cout << "Capture Endpoints:\n";
    for (const auto& d : devices) {
        if (!d.is_capture) continue;
        std::cout << "  [Capture] " << wide_to_utf8(d.name) << "\n";
    }

    std::cout << "Render Endpoints:\n";
    for (const auto& d : devices) {
        if (d.is_capture) continue;
        std::cout << "  [Render]  " << wide_to_utf8(d.name) << "\n";
    }

    return 0;
}

int run_disable_usb_suspend() {
    std::string detail;
    std::string err;
    if (echoa::disable_usb_selective_suspend(detail, err)) {
        std::cout << "[OK] USB Selective Suspend: " << detail << "\n";
        return 0;
    }
    std::cerr << "[error] Failed to disable USB Selective Suspend: " << err << "\n";
    if (!detail.empty()) {
        std::cerr << "  Current status: " << detail << "\n";
    }
    return 1;
}

int run_test_tone(CliOptions opts) {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    disable_process_power_throttling();
    TimerResolutionGuard timer_guard(1);
    resolve_target_dac_if_auto(opts);

    echoa::IsoStreamConfig cfg;
    cfg.vid = opts.vid;
    cfg.pid = opts.pid;
    cfg.mi = opts.mi;
    cfg.sample_rate = opts.rate;
    cfg.buffer_ms = opts.buffer_ms;
    cfg.urb_ms = opts.urb_ms;
    cfg.volume_db = 0.0f;

    echoa::WinUsbUac2Streamer streamer;
    std::string err;
    if (!streamer.open(cfg, err)) {
        std::cerr << "[error] Failed to open UAC2 device (VID_" << format_hex4(opts.vid)
                  << "&PID_" << format_hex4(opts.pid) << "): " << err << "\n"
                  << "Hint: Open Anti-Pop DAC Configurator (antipop_dac_configurator.exe) to bind libusbK.\n";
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

int run_bridge(CliOptions opts) {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    disable_process_power_throttling();
    TimerResolutionGuard timer_guard(1);
    resolve_target_dac_if_auto(opts);

    echoa::AdaptiveBufferController adaptive_ctrl;
    uint32_t active_target_ms = opts.adaptive ? adaptive_ctrl.current_ms() : opts.buffer_ms;
    const uint32_t usb_buf_ms = opts.adaptive ? 24U : opts.buffer_ms;
    const uint32_t effective_urb_ms = opts.adaptive ? 4U : opts.urb_ms;

    echoa::IsoStreamConfig iso_cfg;
    iso_cfg.vid = opts.vid;
    iso_cfg.pid = opts.pid;
    iso_cfg.mi = opts.mi;
    iso_cfg.sample_rate = opts.rate;
    iso_cfg.buffer_ms = usb_buf_ms;
    iso_cfg.urb_ms = effective_urb_ms;
    iso_cfg.volume_db = static_cast<float>(opts.volume_db);

    echoa::WinUsbUac2Streamer streamer;
    std::string err;
    if (!streamer.open(iso_cfg, err)) {
        std::cerr << "[error] Failed to open UAC2 device (VID_" << format_hex4(opts.vid)
                  << "&PID_" << format_hex4(opts.pid) << "): " << err << "\n"
                  << "Hint: Open Anti-Pop DAC Configurator (antipop_dac_configurator.exe) to bind libusbK.\n";
        return 1;
    }

    const size_t usb_prequeue_urbs = std::max<size_t>(4u, usb_buf_ms / std::max<uint32_t>(1u, effective_urb_ms));
    const size_t usb_prequeue_frames =
        usb_prequeue_urbs * static_cast<size_t>((static_cast<uint64_t>(opts.rate) * effective_urb_ms) / 1000u);
    const uint32_t max_ring_ms =
        opts.adaptive ? std::max<uint32_t>(opts.buffer_ms, adaptive_ctrl.max_ms()) : opts.buffer_ms;
    const double max_fill_frames = static_cast<double>(max_ring_ms) * static_cast<double>(opts.rate) / 1000.0;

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
        case RunMode::ListDacs:
            return run_list_dacs();
        case RunMode::Inspect:
            return run_inspect(opts);
        case RunMode::DisableUsbSuspend:
            return run_disable_usb_suspend();
        case RunMode::TestTone:
            return run_test_tone(opts);
        case RunMode::Run:
            return run_bridge(opts);
        default:
            print_usage(argv[0]);
            return 1;
    }
}
