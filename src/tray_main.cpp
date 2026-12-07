#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbt.h>
#include <shellapi.h>

#include "drift_resampler.hpp"
#include "spsc_ring.hpp"
#include "tray_config.hpp"
#include "uac2_descriptors.hpp"
#include "wasapi_capture.hpp"
#include "winusb_uac2.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr wchar_t kMutexName[] = L"Local\\AntiPopDacTrayMutex";
constexpr wchar_t kWindowClassName[] = L"AntiPopDacTrayHiddenWindow";
constexpr wchar_t kRunSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kLegacyRunValueName[] = L"EchoAUac2Tray";
constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT WM_TRAY_UPDATE = WM_APP + 2;
constexpr UINT kTrayIconId = 1;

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

    // ProcessPowerThrottling = 4; ExecutionSpeed (0x1) + IgnoreTimerResolution (0x4)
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

enum MenuCmd : UINT {
    IDM_RATE_AUTO = 1001,
    IDM_RATE_48000 = 1002,
    IDM_RATE_96000 = 1003,
    IDM_RATE_192000 = 1004,
    IDM_RATE_384000 = 1005,
    IDM_BUF_ADAPTIVE = 1010,
    IDM_BUF_8 = 1011,
    IDM_BUF_16 = 1012,
    IDM_BUF_24 = 1013,
    IDM_BUF_32 = 1014,
    IDM_BUF_48 = 1015,
    IDM_TOGGLE_VOL_SYNC = 1021,
    IDM_TOGGLE_PAUSE = 1022,
    IDM_TOGGLE_STARTUP = 1023,
    IDM_OPEN_LOG = 1031,
    IDM_EXIT = 1041,
    IDM_INPUT_NORMAL = 1051,
    IDM_INPUT_HIFI = 1052,
    IDM_DAC_AUTO = 2000,
    IDM_OPEN_CONFIGURATOR = 2001,
    IDM_DAC_ITEM_BASE = 2100
};

struct MenuDacChoice {
    std::string name;
    uint16_t vid = 0;
    uint16_t pid = 0;
    int16_t mi = -1;
    bool connected = false;
    bool ready = false;
};

bool is_hifi_input_name(const std::string& input) {
    std::string lower = input;
    for (char& ch : lower) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return lower.find("hi-fi") != std::string::npos;
}

bool contains_ci_w(const std::wstring& hay, const std::wstring& needle) {
    if (needle.empty() || hay.size() < needle.size()) {
        return false;
    }
    auto to_low = [](wchar_t c) -> wchar_t {
        return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    };
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (to_low(hay[i + j]) != to_low(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

enum class TrayVisualState {
    Waiting,
    Streaming,
    Glitch,
    Paused,
    Suspended,
    Error
};

std::string format_with_commas(uint32_t value) {
    std::string s = std::to_string(value);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) {
        s.insert(static_cast<size_t>(i), ",");
    }
    return s;
}

std::string format_vid_pid_hex(uint16_t vid, uint16_t pid) {
    std::ostringstream oss;
    oss << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << vid
        << ":" << std::setw(4) << std::setfill('0') << pid;
    return oss.str();
}

std::string format_mi_str(int16_t mi) {
    if (mi < 0) {
        return "Single";
    }
    std::ostringstream oss;
    oss << "MI_" << std::uppercase << std::hex << std::setw(2) << std::setfill('0') << (mi & 0xFF);
    return oss.str();
}

std::wstring get_current_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() >= 32768) {
            return {};
        }
        buf.resize(buf.size() * 2);
    }
}

std::wstring get_exe_dir() {
    std::wstring exe = get_current_exe_path();
    size_t pos = exe.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return L".";
    }
    return exe.substr(0, pos);
}

void migrate_legacy_startup_entry_if_present(const std::wstring& new_exe_path) {
    if (echoa::is_startup_enabled() || new_exe_path.empty()) {
        return;
    }
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    LONG rc = RegQueryValueExW(hKey, kLegacyRunValueName, nullptr, &type, nullptr, &bytes);
    RegCloseKey(hKey);
    if (rc == ERROR_SUCCESS && bytes > sizeof(wchar_t)) {
        std::string err;
        (void)echoa::set_startup_enabled(true, new_exe_path, err);
    }
}

HICON create_status_icon(int size, uint8_t r, uint8_t g, uint8_t b) {
    if (size <= 0) {
        return nullptr;
    }

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hbm_color = CreateDIBSection(
        hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hbm_color || !bits) {
        if (hbm_color) {
            DeleteObject(hbm_color);
        }
        return nullptr;
    }

    auto* px = static_cast<uint32_t*>(bits);
    const double center = (static_cast<double>(size) - 1.0) * 0.5;
    const double outer_r = static_cast<double>(size) * 0.44;
    const double inner_r = static_cast<double>(size) * 0.36;

    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const double dx = static_cast<double>(x) - center;
            const double dy = static_cast<double>(y) - center;
            const double dist = std::sqrt(dx * dx + dy * dy);

            double alpha_f = 0.0;
            if (dist <= outer_r + 0.75) {
                alpha_f = std::clamp(outer_r + 0.75 - dist, 0.0, 1.0);
            }

            uint8_t out_a = static_cast<uint8_t>(std::lround(alpha_f * 255.0));
            uint8_t out_r = 0;
            uint8_t out_g = 0;
            uint8_t out_b = 0;

            if (out_a > 0) {
                double cr = static_cast<double>(r);
                double cg = static_cast<double>(g);
                double cb = static_cast<double>(b);

                if (dist > inner_r) {
                    cr *= 0.40;
                    cg *= 0.40;
                    cb *= 0.40;
                } else if (dx + dy < -outer_r * 0.25) {
                    cr = std::min(255.0, cr + 28.0);
                    cg = std::min(255.0, cg + 28.0);
                    cb = std::min(255.0, cb + 28.0);
                }

                out_r = static_cast<uint8_t>(std::lround(cr * alpha_f));
                out_g = static_cast<uint8_t>(std::lround(cg * alpha_f));
                out_b = static_cast<uint8_t>(std::lround(cb * alpha_f));
            }

            px[y * size + x] = (static_cast<uint32_t>(out_a) << 24) |
                               (static_cast<uint32_t>(out_r) << 16) |
                               (static_cast<uint32_t>(out_g) << 8) |
                               static_cast<uint32_t>(out_b);
        }
    }

    const size_t mask_stride = static_cast<size_t>(((size + 15) / 16) * 2);
    std::vector<uint8_t> mask_bits(mask_stride * static_cast<size_t>(size), 0);
    HBITMAP hbm_mask = CreateBitmap(size, size, 1, 1, mask_bits.data());
    if (!hbm_mask) {
        DeleteObject(hbm_color);
        return nullptr;
    }

    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hbm_mask;
    ii.hbmColor = hbm_color;
    HICON hicon = CreateIconIndirect(&ii);

    DeleteObject(hbm_color);
    DeleteObject(hbm_mask);
    return hicon;
}

struct StatusIconSet {
    HICON green_16 = nullptr;
    HICON amber_16 = nullptr;
    HICON red_16 = nullptr;
    HICON green_32 = nullptr;
    HICON amber_32 = nullptr;
    HICON red_32 = nullptr;

    ~StatusIconSet() {
        destroy();
    }

    bool create() {
        destroy();
        green_16 = create_status_icon(16, 46, 204, 113);
        amber_16 = create_status_icon(16, 243, 156, 18);
        red_16 = create_status_icon(16, 220, 68, 55);
        green_32 = create_status_icon(32, 46, 204, 113);
        amber_32 = create_status_icon(32, 243, 156, 18);
        red_32 = create_status_icon(32, 220, 68, 55);
        if (!green_16 || !amber_16 || !red_16 || !green_32 || !amber_32 || !red_32) {
            destroy();
            return false;
        }
        return true;
    }

    void destroy() {
        auto free_icon = [](HICON& h) {
            if (h) {
                DestroyIcon(h);
                h = nullptr;
            }
        };
        free_icon(green_16);
        free_icon(amber_16);
        free_icon(red_16);
        free_icon(green_32);
        free_icon(amber_32);
        free_icon(red_32);
    }

    HICON pick_small(TrayVisualState st) const {
        switch (st) {
            case TrayVisualState::Streaming:
                return green_16;
            case TrayVisualState::Waiting:
            case TrayVisualState::Glitch:
                return amber_16;
            case TrayVisualState::Paused:
            case TrayVisualState::Suspended:
            case TrayVisualState::Error:
            default:
                return red_16;
        }
    }

    HICON pick_large(TrayVisualState st) const {
        switch (st) {
            case TrayVisualState::Streaming:
                return green_32;
            case TrayVisualState::Waiting:
            case TrayVisualState::Glitch:
                return amber_32;
            case TrayVisualState::Paused:
            case TrayVisualState::Suspended:
            case TrayVisualState::Error:
            default:
                return red_32;
        }
    }
};

struct TrayTelemetry {
    TrayVisualState visual = TrayVisualState::Waiting;
    std::string status_text = "Waiting for device...";
    std::string dac_label = "Auto DAC";
    std::string dac_id_info;
    std::string backend_name = "-";
    std::string input_label = "Normal";
    uint32_t active_rate = 0;
    uint32_t configured_rate = 0;
    uint32_t buffer_ms = 16;
    bool adaptive_buffer = true;
    double fill_ms = 0.0;
    double drift_ppm = 0.0;
    uint64_t iso_errors = 0;
    uint64_t underruns = 0;
    uint64_t cap_glitches = 0;
    uint64_t ring_overruns = 0;
    bool vol_sync = true;
    bool vol_muted = false;
    int vol_pct = 100;
};

struct ResolvedDacTarget {
    uint16_t vid = 0;
    uint16_t pid = 0;
    int16_t mi = -1;
    std::string label = "Auto DAC";
    std::string id_info;
};

struct AppState {
    std::wstring config_path;
    std::wstring log_path;
    StatusIconSet icons;

    HWND hwnd = nullptr;
    UINT msg_taskbar_created = 0;
    UINT msg_reload_config = 0;
    UINT msg_release_usb = 0;
    NOTIFYICONDATAW nid{};
    bool tray_added = false;
    TrayVisualState last_icon_state = TrayVisualState::Waiting;

    std::mutex mtx;
    std::condition_variable cv;
    std::condition_variable usb_idle_cv;

    echoa::TrayConfig cfg;
    uint64_t config_gen = 1;
    bool paused = false;
    bool suspended = false;
    bool quit = false;
    bool device_event = false;
    bool usb_active = false;

    std::vector<echoa::Uac2DeviceRecord> cached_dacs;
    std::vector<MenuDacChoice> menu_dacs;
    TrayTelemetry telemetry;
    std::thread supervisor_thread;

    void notify_ui() {
        HWND h = hwnd;
        if (h) {
            PostMessageW(h, WM_TRAY_UPDATE, 0, 0);
        }
    }

    void set_suspended(bool s) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            suspended = s;
            if (!s) {
                device_event = true;
            }
        }
        cv.notify_all();
    }

    void wait_usb_idle(int timeout_ms) {
        std::unique_lock<std::mutex> lock(mtx);
        usb_idle_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]() {
            return !usb_active || quit;
        });
    }

    void notify_device_change() {
        {
            std::lock_guard<std::mutex> lock(mtx);
            device_event = true;
        }
        cv.notify_all();
    }

    void request_quit() {
        {
            std::lock_guard<std::mutex> lock(mtx);
            quit = true;
        }
        cv.notify_all();
    }
};

ResolvedDacTarget resolve_target_dac(
    const echoa::TrayConfig& cfg,
    const std::vector<echoa::Uac2DeviceRecord>& live)
{
    ResolvedDacTarget target;

    auto profile_lookup = [&](uint16_t vid, uint16_t pid, int16_t mi) -> const echoa::DacProfile* {
        for (const auto& p : cfg.profiles) {
            if (p.vid == vid && p.pid == pid && (p.mi == mi || p.mi < 0 || mi < 0)) {
                return &p;
            }
        }
        return nullptr;
    };

    if (cfg.auto_select_dac) {
        auto is_enabled_live = [&](const echoa::Uac2DeviceRecord& d) -> bool {
            const auto* p = profile_lookup(d.vid, d.pid, d.mi);
            return (p == nullptr) ? true : p->enabled;
        };

        // 1. Prefer previously active DAC if still connected, bound, and enabled
        if (cfg.vid != 0 && cfg.pid != 0) {
            for (const auto& d : live) {
                if (d.vid == cfg.vid && d.pid == cfg.pid &&
                    d.is_bound_ready() && is_enabled_live(d)) {
                    target.vid = d.vid;
                    target.pid = d.pid;
                    target.mi = d.mi;
                    target.label = d.display_name();
                    target.id_info = d.vid_pid_hex() + " " + d.interface_label();
                    return target;
                }
            }
        }

        // 2. Pick first connected, bound, and enabled UAC2 DAC
        for (const auto& d : live) {
            if (d.is_bound_ready() && is_enabled_live(d)) {
                target.vid = d.vid;
                target.pid = d.pid;
                target.mi = d.mi;
                target.label = d.display_name();
                target.id_info = d.vid_pid_hex() + " " + d.interface_label();
                return target;
            }
        }

        // 3. Pick any connected & bound UAC2 DAC even if unchecked, if nothing else ready
        for (const auto& d : live) {
            if (d.is_bound_ready()) {
                target.vid = d.vid;
                target.pid = d.pid;
                target.mi = d.mi;
                target.label = d.display_name();
                target.id_info = d.vid_pid_hex() + " " + d.interface_label();
                return target;
            }
        }

        // 4. Connected UAC2 DAC awaiting libusbK binding (gives accurate waiting message)
        for (const auto& d : live) {
            if (is_enabled_live(d)) {
                target.vid = d.vid;
                target.pid = d.pid;
                target.mi = d.mi;
                target.label = d.display_name();
                target.id_info = d.vid_pid_hex() + " " + d.interface_label();
                return target;
            }
        }

        // 5. Saved enabled profile fallback
        for (const auto& p : cfg.profiles) {
            if (p.enabled && p.vid != 0 && p.pid != 0) {
                target.vid = p.vid;
                target.pid = p.pid;
                target.mi = p.mi;
                target.label = p.name.empty() ? format_vid_pid_hex(p.vid, p.pid) : p.name;
                target.id_info = format_vid_pid_hex(p.vid, p.pid) + " " + format_mi_str(p.mi);
                return target;
            }
        }
    }

    // Explicit DAC selection or direct vid/pid config
    target.vid = cfg.vid;
    target.pid = cfg.pid;
    target.mi = cfg.mi;
    if (target.vid != 0 && target.pid != 0) {
        for (const auto& d : live) {
            if (d.vid == target.vid && d.pid == target.pid &&
                (target.mi < 0 || d.mi == target.mi || d.mi < 0)) {
                target.label = d.display_name();
                if (target.mi < 0) target.mi = d.mi;
                target.id_info = d.vid_pid_hex() + " " + format_mi_str(target.mi);
                return target;
            }
        }
        const auto* p = profile_lookup(target.vid, target.pid, target.mi);
        if (p && !p->name.empty()) {
            target.label = p->name;
        } else {
            target.label = format_vid_pid_hex(target.vid, target.pid);
        }
        target.id_info = format_vid_pid_hex(target.vid, target.pid) + " " + format_mi_str(target.mi);
    }
    return target;
}

std::string short_dac_prefix(const std::string& label) {
    if (label.empty()) {
        return "DAC";
    }
    if (label.size() <= 20) {
        return label;
    }
    return label.substr(0, 17) + "...";
}

void set_nid_tooltip(NOTIFYICONDATAW& nid, const std::wstring& tip) {
    constexpr size_t kMaxChars = 127;
    const size_t n = std::min(tip.size(), kMaxChars);
    std::copy_n(tip.data(), n, nid.szTip);
    nid.szTip[n] = L'\0';
}

std::wstring build_tooltip(const TrayTelemetry& t) {
    std::ostringstream oss;
    const std::string prefix = short_dac_prefix(t.dac_label);
    switch (t.visual) {
        case TrayVisualState::Streaming:
        case TrayVisualState::Glitch: {
            uint32_t rate_khz = t.active_rate / 1000U;
            oss << prefix << " [" << t.input_label << "] | " << rate_khz << "kHz | "
                << t.buffer_ms << (t.adaptive_buffer ? "ms(A) | " : "ms | ");
            if (!t.vol_sync) {
                oss << "Vol Fixed";
            } else if (t.vol_muted) {
                oss << "MUTE";
            } else {
                oss << t.vol_pct << "%";
            }
            oss << " | " << (t.iso_errors + t.underruns + t.cap_glitches + t.ring_overruns) << " err";
            break;
        }
        case TrayVisualState::Waiting:
            oss << prefix << " [" << t.input_label << "] | " << t.status_text;
            break;
        case TrayVisualState::Paused:
            oss << prefix << " [" << t.input_label << "] | Paused";
            break;
        case TrayVisualState::Suspended:
            oss << prefix << " [" << t.input_label << "] | Suspended";
            break;
        case TrayVisualState::Error:
            oss << prefix << " [" << t.input_label << "] | " << t.status_text;
            break;
    }
    return echoa::utf8_to_wide(oss.str());
}

void update_tray_icon(AppState& app, bool force_add = false) {
    if (!app.hwnd) {
        return;
    }

    TrayTelemetry snap;
    {
        std::lock_guard<std::mutex> lock(app.mtx);
        snap = app.telemetry;
    }

    HICON small_icon = app.icons.pick_small(snap.visual);
    HICON large_icon = app.icons.pick_large(snap.visual);

    app.nid.cbSize = sizeof(NOTIFYICONDATAW);
    app.nid.hWnd = app.hwnd;
    app.nid.uID = kTrayIconId;
    app.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    app.nid.uCallbackMessage = WM_TRAYICON;
    app.nid.hIcon = small_icon;
    set_nid_tooltip(app.nid, build_tooltip(snap));

    if (!app.tray_added || force_add) {
        if (Shell_NotifyIconW(NIM_ADD, &app.nid)) {
            app.tray_added = true;
        }
    } else {
        if (!Shell_NotifyIconW(NIM_MODIFY, &app.nid)) {
            if (Shell_NotifyIconW(NIM_ADD, &app.nid)) {
                app.tray_added = true;
            }
        }
    }

    if (snap.visual != app.last_icon_state || force_add) {
        SendMessageW(app.hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small_icon));
        SendMessageW(app.hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(large_icon));
        app.last_icon_state = snap.visual;
    }
}

void supervisor_main(AppState* app) {
    echoa::append_tray_log(app->log_path, "Supervisor thread started.");

    std::string last_logged_error;
    TrayVisualState last_logged_state = TrayVisualState::Paused;

    auto set_idle_telemetry = [&](TrayVisualState vis, const std::string& text,
                                  const ResolvedDacTarget& dac,
                                  const echoa::TrayConfig& c) {
        {
            std::lock_guard<std::mutex> lock(app->mtx);
            app->telemetry.visual = vis;
            app->telemetry.status_text = text;
            app->telemetry.dac_label = dac.label;
            app->telemetry.dac_id_info = dac.id_info;
            app->telemetry.backend_name = "-";
            app->telemetry.input_label = is_hifi_input_name(c.input) ? "Hi-Fi" : "Normal";
            app->telemetry.active_rate = 0;
            app->telemetry.configured_rate = c.rate;
            app->telemetry.adaptive_buffer = c.adaptive_buffer;
            app->telemetry.buffer_ms = c.adaptive_buffer ? 16U : c.buffer_ms;
            app->telemetry.fill_ms = 0.0;
            app->telemetry.drift_ppm = 0.0;
            app->telemetry.iso_errors = 0;
            app->telemetry.underruns = 0;
            app->telemetry.cap_glitches = 0;
            app->telemetry.ring_overruns = 0;
            app->telemetry.vol_sync = c.volume_sync;
            app->telemetry.vol_muted = false;
            app->telemetry.vol_pct = 100;
        }
        app->notify_ui();
    };

    echoa::WinUsbUac2Streamer streamer;

    for (;;) {
        echoa::TrayConfig cfg_snap;
        uint64_t gen_snap = 0;
        bool is_paused = false;
        bool is_suspended = false;
        bool is_quit = false;

        {
            std::unique_lock<std::mutex> lock(app->mtx);
            app->device_event = false;
            cfg_snap = app->cfg;
            gen_snap = app->config_gen;
            is_paused = app->paused;
            is_suspended = app->suspended;
            is_quit = app->quit;
        }

        if (is_quit) {
            break;
        }

        std::string disc_err;
        std::vector<echoa::Uac2DeviceRecord> live_dacs = echoa::discover_uac2_devices(disc_err);
        {
            std::lock_guard<std::mutex> lock(app->mtx);
            app->cached_dacs = live_dacs;
        }
        ResolvedDacTarget dac = resolve_target_dac(cfg_snap, live_dacs);

        if (is_suspended || is_paused) {
            TrayVisualState vis = is_suspended ? TrayVisualState::Suspended : TrayVisualState::Paused;
            std::string label = is_suspended ? "Suspended (sleep)" : "Paused";
            set_idle_telemetry(vis, label, dac, cfg_snap);
            if (last_logged_state != vis) {
                echoa::append_tray_log(app->log_path, "State -> " + label);
                last_logged_state = vis;
                last_logged_error.clear();
            }

            std::unique_lock<std::mutex> lock(app->mtx);
            app->cv.wait(lock, [app, gen_snap]() {
                return app->quit || (!app->paused && !app->suspended) || app->config_gen != gen_snap;
            });
            continue;
        }

        if (dac.vid == 0 || dac.pid == 0) {
            const std::string wait_msg = "No DAC configured — Open Configurator";
            set_idle_telemetry(TrayVisualState::Waiting, wait_msg, dac, cfg_snap);
            if (last_logged_state != TrayVisualState::Waiting || wait_msg != last_logged_error) {
                echoa::append_tray_log(app->log_path, "Waiting: no UAC2 DAC detected or configured.");
                last_logged_state = TrayVisualState::Waiting;
                last_logged_error = wait_msg;
            }

            std::unique_lock<std::mutex> lock(app->mtx);
            app->cv.wait_for(lock, std::chrono::seconds(2), [app, gen_snap]() {
                return app->quit || app->paused || app->suspended ||
                       app->device_event || app->config_gen != gen_snap;
            });
            continue;
        }

        uint32_t resolved_rate = cfg_snap.rate;
        const std::wstring input_w = echoa::utf8_to_wide(cfg_snap.input);
        if (resolved_rate == 0) {
            uint32_t queried = echoa::WasapiCapture::query_device_sample_rate(input_w);
            resolved_rate = (queried != 0) ? queried : 48000U;
        }

        const bool adaptive_mode = cfg_snap.adaptive_buffer;
        echoa::AdaptiveBufferController adaptive_ctrl;
        uint32_t active_target_ms = adaptive_mode ? adaptive_ctrl.current_ms() : cfg_snap.buffer_ms;
        const uint32_t usb_buf_ms = adaptive_mode ? 24U : cfg_snap.buffer_ms;
        const uint32_t effective_urb_ms =
            (usb_buf_ms >= 24) ? 4U : std::max<uint32_t>(2U, cfg_snap.urb_ms);

        echoa::IsoStreamConfig iso_cfg;
        iso_cfg.vid = dac.vid;
        iso_cfg.pid = dac.pid;
        iso_cfg.mi = dac.mi;
        iso_cfg.sample_rate = resolved_rate;
        iso_cfg.buffer_ms = usb_buf_ms;
        iso_cfg.urb_ms = effective_urb_ms;
        iso_cfg.volume_db = cfg_snap.volume_db;

        std::string err;
        {
            std::lock_guard<std::mutex> lock(app->mtx);
            app->usb_active = true;
        }

        if (!streamer.open(iso_cfg, err)) {
            streamer.close();
            {
                std::lock_guard<std::mutex> lock(app->mtx);
                app->usb_active = false;
            }
            app->usb_idle_cv.notify_all();

            set_idle_telemetry(TrayVisualState::Waiting, "Waiting for device...", dac, cfg_snap);
            if (last_logged_state != TrayVisualState::Waiting || err != last_logged_error) {
                echoa::append_tray_log(app->log_path, "Waiting for USB DAC (" + dac.id_info + "): " + err);
                last_logged_state = TrayVisualState::Waiting;
                last_logged_error = err;
            }

            std::unique_lock<std::mutex> lock(app->mtx);
            app->cv.wait_for(lock, std::chrono::seconds(2), [app, gen_snap]() {
                return app->quit || app->paused || app->suspended ||
                       app->device_event || app->config_gen != gen_snap;
            });
            continue;
        }

        const size_t usb_prequeue_urbs = std::max<size_t>(4u, usb_buf_ms / effective_urb_ms);
        const size_t usb_prequeue_frames =
            usb_prequeue_urbs * static_cast<size_t>((static_cast<uint64_t>(resolved_rate) * effective_urb_ms) / 1000u);
        const uint32_t max_ring_ms =
            adaptive_mode ? std::max<uint32_t>(cfg_snap.buffer_ms, adaptive_ctrl.max_ms()) : cfg_snap.buffer_ms;
        const double max_fill_frames =
            static_cast<double>(max_ring_ms) * static_cast<double>(resolved_rate) / 1000.0;
        const double target_fill_frames =
            static_cast<double>(active_target_ms) * static_cast<double>(resolved_rate) / 1000.0;
        const size_t min_ring_samples = std::max<size_t>(
            4096,
            (usb_prequeue_frames + static_cast<size_t>(std::ceil(max_fill_frames))) * 4ULL * 2ULL);
        echoa::SpscRing<float> ring(min_ring_samples);

        echoa::ResamplerConfig r_cfg;
        r_cfg.target_fill_frames = target_fill_frames;
        r_cfg.sample_rate = static_cast<double>(resolved_rate);
        echoa::DriftResampler resampler(r_cfg);

        echoa::WasapiCapture capture;
        if (!capture.start(input_w, resolved_rate, ring, err)) {
            capture.stop();
            streamer.close();
            {
                std::lock_guard<std::mutex> lock(app->mtx);
                app->usb_active = false;
            }
            app->usb_idle_cv.notify_all();

            std::string status = "WASAPI input unavailable";
            set_idle_telemetry(TrayVisualState::Error, status, dac, cfg_snap);
            if (last_logged_state != TrayVisualState::Error || err != last_logged_error) {
                echoa::append_tray_log(app->log_path, "WASAPI start failed (" + cfg_snap.input + "): " + err);
                last_logged_state = TrayVisualState::Error;
                last_logged_error = err;
            }

            std::unique_lock<std::mutex> lock(app->mtx);
            app->cv.wait_for(lock, std::chrono::seconds(2), [app, gen_snap]() {
                return app->quit || app->paused || app->suspended ||
                       app->device_event || app->config_gen != gen_snap;
            });
            continue;
        }

        echoa::WindowsVolumeMonitor vol_monitor;
        bool vol_sync_active = cfg_snap.volume_sync;
        if (vol_sync_active) {
            std::string vol_err;
            if (!vol_monitor.start(input_w, vol_err)) {
                echoa::append_tray_log(
                    app->log_path,
                    "WindowsVolumeMonitor failed (" + vol_err + "); using unity gain.");
                vol_sync_active = false;
            }
        }

        const size_t prefill_samples =
            (usb_prequeue_frames + static_cast<size_t>(target_fill_frames)) * 2ULL;
        const auto prefill_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
        while (ring.available_read() < prefill_samples &&
               std::chrono::steady_clock::now() < prefill_deadline) {
            {
                std::lock_guard<std::mutex> lock(app->mtx);
                if (app->quit || app->paused || app->suspended || app->config_gen != gen_snap) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        const float gain_alpha = 1.0f - std::exp(-1.0f / (0.010f * static_cast<float>(resolved_rate)));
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
            capture.stop();
            if (vol_sync_active) {
                vol_monitor.stop();
            }
            streamer.close();
            {
                std::lock_guard<std::mutex> lock(app->mtx);
                app->usb_active = false;
            }
            app->usb_idle_cv.notify_all();

            set_idle_telemetry(TrayVisualState::Error, "Stream start failed", dac, cfg_snap);
            if (last_logged_state != TrayVisualState::Error || err != last_logged_error) {
                echoa::append_tray_log(app->log_path, "WinUsbUac2Streamer::start failed: " + err);
                last_logged_state = TrayVisualState::Error;
                last_logged_error = err;
            }

            std::unique_lock<std::mutex> lock(app->mtx);
            app->cv.wait_for(lock, std::chrono::seconds(2), [app, gen_snap]() {
                return app->quit || app->paused || app->suspended ||
                       app->device_event || app->config_gen != gen_snap;
            });
            continue;
        }

        const std::string backend = streamer.backend_name();
        const echoa::WasapiStats init_cap_st = capture.stats();
        echoa::append_tray_log(
            app->log_path,
            "Streaming started: dac=\"" + dac.label + "\" (" + dac.id_info + ")" +
            " backend=" + backend +
            " rate=" + std::to_string(resolved_rate) + "Hz" +
            (cfg_snap.rate == 0 ? " (Auto)" : "") +
            " cap_rate=" + std::to_string(init_cap_st.sample_rate) + "Hz" +
            " buffer=" + std::to_string(active_target_ms) + "ms" +
            (adaptive_mode ? " (Adaptive 16-48ms, usb=" + std::to_string(usb_buf_ms) + "ms)" : " (Fixed)") +
            " urb_ms=" + std::to_string(effective_urb_ms) + "ms" +
            " vol_sync=" + (vol_sync_active ? "on" : "off"));
        if (!streamer.backend_warning().empty()) {
            echoa::append_tray_log(app->log_path, "Backend warning: " + streamer.backend_warning());
        }
        last_logged_state = TrayVisualState::Streaming;
        last_logged_error.clear();
        SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);

        uint64_t prev_iso_err = 0;
        uint64_t prev_underruns = 0;
        uint64_t prev_glitches = 0;
        uint64_t prev_overruns = 0;
        uint64_t prev_pipe_resyncs = 0;
        const auto stream_start_tp = std::chrono::steady_clock::now();
        auto last_glitch_tp = std::chrono::steady_clock::time_point::min();
        auto last_iso_err_log_tp = std::chrono::steady_clock::time_point::min();
        auto last_cap_ovr_log_tp = std::chrono::steady_clock::time_point::min();
        bool need_reconnect_delay = false;

        for (;;) {
            const echoa::IsoStats iso_st = streamer.stats();
            const echoa::WasapiStats cap_st = capture.stats();
            const double fill_frames = resampler.last_fill_frames();
            const double fill_ms = (fill_frames * 1000.0) / static_cast<double>(resolved_rate);
            const double drift_ppm = resampler.current_ppm();
            const uint64_t total_underruns = iso_st.underruns + resampler.underruns();
            const uint64_t ring_overruns = ring.overrun_count();

            const auto now = std::chrono::steady_clock::now();
            const bool past_warmup = (now - stream_start_tp >= std::chrono::seconds(1));
            if (past_warmup &&
                (iso_st.iso_errors > prev_iso_err ||
                 total_underruns > prev_underruns ||
                 cap_st.glitches > prev_glitches ||
                 ring_overruns > prev_overruns)) {
                last_glitch_tp = now;
            }
            if (iso_st.iso_errors > prev_iso_err &&
                (last_iso_err_log_tp == std::chrono::steady_clock::time_point::min() ||
                 now - last_iso_err_log_tp >= std::chrono::seconds(2))) {
                std::ostringstream eoss;
                eoss << "ISO error (+" << (iso_st.iso_errors - prev_iso_err)
                     << "): urb_hdr=0x" << std::hex << std::uppercase << iso_st.last_urb_status
                     << " pkt_status=0x" << iso_st.last_pkt_status
                     << std::dec << " win32=" << iso_st.last_win32_err
                     << " max_urb_ms=" << std::fixed << std::setprecision(2) << iso_st.max_completion_ms
                     << " fill_ms=" << fill_ms
                     << " underruns=" << total_underruns;
                echoa::append_tray_log(app->log_path, eoss.str());
                last_iso_err_log_tp = now;
            }
            if (past_warmup &&
                (cap_st.glitches > prev_glitches || ring_overruns > prev_overruns) &&
                (last_cap_ovr_log_tp == std::chrono::steady_clock::time_point::min() ||
                 now - last_cap_ovr_log_tp >= std::chrono::seconds(2))) {
                std::ostringstream goss;
                goss << "Capture glitch/overrun: cap_glitches=" << cap_st.glitches
                     << " (+" << (cap_st.glitches - prev_glitches) << ")"
                     << " ring_overruns=" << ring_overruns
                     << " (+" << (ring_overruns - prev_overruns) << ")"
                     << " fill_ms=" << std::fixed << std::setprecision(2) << fill_ms
                     << " drift_ppm=" << std::setprecision(1) << drift_ppm;
                echoa::append_tray_log(app->log_path, goss.str());
                last_cap_ovr_log_tp = now;
            }
            prev_iso_err = iso_st.iso_errors;
            prev_underruns = total_underruns;
            prev_glitches = cap_st.glitches;
            prev_overruns = ring_overruns;
            if (iso_st.pipe_resyncs > prev_pipe_resyncs) {
                echoa::append_tray_log(
                    app->log_path,
                    "libusbK ISO pipe resynced (total=" + std::to_string(iso_st.pipe_resyncs) + ")");
                prev_pipe_resyncs = iso_st.pipe_resyncs;
            }

            if (adaptive_mode && past_warmup) {
                const double elapsed_sec =
                    std::chrono::duration<double>(now - stream_start_tp).count();
                uint32_t next_ms = active_target_ms;
                if (adaptive_ctrl.update(total_underruns, elapsed_sec, next_ms)) {
                    active_target_ms = next_ms;
                    const double next_frames =
                        static_cast<double>(next_ms) * static_cast<double>(resolved_rate) / 1000.0;
                    resampler.set_target_fill_frames(next_frames);
                    echoa::append_tray_log(
                        app->log_path,
                        "Adaptive SPSC ring target -> " + std::to_string(next_ms) + " ms (seamless, 0 cutout)");
                }
            }

            const bool recent_glitch =
                (last_glitch_tp != std::chrono::steady_clock::time_point::min()) &&
                (now - last_glitch_tp < std::chrono::seconds(5));
            const bool clean_stream = !recent_glitch;

            bool vol_muted = false;
            int vol_pct = 100;
            if (vol_sync_active) {
                echoa::VolumeState vst = vol_monitor.state();
                vol_muted = vst.muted;
                vol_pct = static_cast<int>(std::lround(std::clamp(vst.scalar, 0.0f, 1.0f) * 100.0f));
            }

            {
                std::lock_guard<std::mutex> lock(app->mtx);
                app->telemetry.visual = clean_stream ? TrayVisualState::Streaming : TrayVisualState::Glitch;
                app->telemetry.status_text = clean_stream ? "Streaming" : "Streaming (glitches)";
                app->telemetry.dac_label = dac.label;
                app->telemetry.dac_id_info = dac.id_info;
                app->telemetry.backend_name = backend;
                app->telemetry.input_label = is_hifi_input_name(cfg_snap.input) ? "Hi-Fi" : "Normal";
                app->telemetry.active_rate = resolved_rate;
                app->telemetry.configured_rate = cfg_snap.rate;
                app->telemetry.adaptive_buffer = adaptive_mode;
                app->telemetry.buffer_ms = active_target_ms;
                app->telemetry.fill_ms = fill_ms;
                app->telemetry.drift_ppm = drift_ppm;
                app->telemetry.iso_errors = iso_st.iso_errors;
                app->telemetry.underruns = total_underruns;
                app->telemetry.cap_glitches = cap_st.glitches;
                app->telemetry.ring_overruns = ring_overruns;
                app->telemetry.vol_sync = vol_sync_active;
                app->telemetry.vol_muted = vol_muted;
                app->telemetry.vol_pct = vol_pct;
            }
            app->notify_ui();

            if (!streamer.is_running() || streamer.has_fatal_error()) {
                echoa::append_tray_log(
                    app->log_path,
                    "USB stream stopped or fatal error detected; tearing down to reconnect.");
                need_reconnect_delay = true;
                break;
            }

            bool woke_for_control = false;
            bool woke_for_device = false;
            {
                std::unique_lock<std::mutex> lock(app->mtx);
                app->cv.wait_for(lock, std::chrono::milliseconds(500), [app, gen_snap]() {
                    return app->quit || app->paused || app->suspended ||
                           app->device_event || app->config_gen != gen_snap;
                });
                woke_for_control = app->quit || app->paused || app->suspended || app->config_gen != gen_snap;
                woke_for_device = app->device_event;
                app->device_event = false;
            }

            if (woke_for_control) {
                break;
            }

            if (woke_for_device && cfg_snap.rate == 0) {
                uint32_t new_rate = echoa::WasapiCapture::query_device_sample_rate(input_w);
                if (new_rate != 0 && new_rate != resolved_rate) {
                    echoa::append_tray_log(
                        app->log_path,
                        "Windows sample rate changed (" + std::to_string(resolved_rate) +
                        " -> " + std::to_string(new_rate) + " Hz); reconnecting.");
                    break;
                }
            }
        }

        SetThreadExecutionState(ES_CONTINUOUS);
        streamer.stop();
        capture.stop();
        if (vol_sync_active) {
            vol_monitor.stop();
        }
        streamer.close();
        {
            std::lock_guard<std::mutex> lock(app->mtx);
            app->usb_active = false;
        }
        app->usb_idle_cv.notify_all();

        if (need_reconnect_delay) {
            set_idle_telemetry(TrayVisualState::Waiting, "Reconnecting...", dac, cfg_snap);
            std::unique_lock<std::mutex> lock(app->mtx);
            app->cv.wait_for(lock, std::chrono::seconds(2), [app, gen_snap]() {
                return app->quit || app->paused || app->suspended ||
                       app->device_event || app->config_gen != gen_snap;
            });
        }
    }

    echoa::append_tray_log(app->log_path, "Supervisor thread exiting.");
}

void append_disabled_info(HMENU menu, const std::string& utf8_text) {
    std::wstring w = echoa::utf8_to_wide(utf8_text);
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, w.c_str());
}

std::vector<MenuDacChoice> build_dac_choices(
    const echoa::TrayConfig& cfg,
    const std::vector<echoa::Uac2DeviceRecord>& live)
{
    std::vector<MenuDacChoice> out;
    for (const auto& d : live) {
        MenuDacChoice m;
        m.name = d.display_name();
        m.vid = d.vid;
        m.pid = d.pid;
        m.mi = d.mi;
        m.connected = true;
        m.ready = d.is_bound_ready();
        out.push_back(std::move(m));
    }
    for (const auto& p : cfg.profiles) {
        if (p.vid == 0 || p.pid == 0) continue;
        bool seen = false;
        for (const auto& m : out) {
            if (m.vid == p.vid && m.pid == p.pid && (m.mi == p.mi || m.mi < 0 || p.mi < 0)) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            MenuDacChoice m;
            m.name = p.name.empty() ? format_vid_pid_hex(p.vid, p.pid) : p.name;
            m.vid = p.vid;
            m.pid = p.pid;
            m.mi = p.mi;
            m.connected = false;
            m.ready = false;
            out.push_back(std::move(m));
        }
    }
    return out;
}

void show_context_menu(HWND hwnd, AppState& app) {
    std::string disc_err;
    std::vector<echoa::Uac2DeviceRecord> live_now = echoa::discover_uac2_devices(disc_err);

    TrayTelemetry t;
    echoa::TrayConfig cfg_snap;
    bool is_paused = false;
    std::vector<MenuDacChoice> choices;
    {
        std::lock_guard<std::mutex> lock(app.mtx);
        if (!live_now.empty()) {
            app.cached_dacs = live_now;
        }
        t = app.telemetry;
        cfg_snap = app.cfg;
        is_paused = app.paused;
        app.menu_dacs = build_dac_choices(cfg_snap, app.cached_dacs);
        choices = app.menu_dacs;
    }

    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }

    append_disabled_info(
        menu,
        "DAC: " + t.dac_label + (t.dac_id_info.empty() ? "" : (" (" + t.dac_id_info + ")")));
    append_disabled_info(menu, "Status: " + t.status_text + " | Backend: " + t.backend_name);
    {
        const bool is_hifi = is_hifi_input_name(cfg_snap.input);
        append_disabled_info(
            menu,
            std::string("Input: ") + (is_hifi ? "Hi-Fi" : "Normal") + " (" + cfg_snap.input + ")");
    }

    {
        std::ostringstream oss;
        oss << "Rate: ";
        if (t.active_rate > 0) {
            oss << format_with_commas(t.active_rate) << " Hz"
                << (cfg_snap.rate == 0 ? " (Auto)" : "");
        } else if (cfg_snap.rate == 0) {
            oss << "Auto (Match Windows)";
        } else {
            oss << format_with_commas(cfg_snap.rate) << " Hz";
        }
        append_disabled_info(menu, oss.str());
    }

    {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1)
            << "Buffer: " << t.buffer_ms << " ms"
            << (cfg_snap.adaptive_buffer ? " (Adaptive)" : " (Fixed)");
        if (t.active_rate > 0) {
            oss << " | Fill: " << t.fill_ms << " ms";
        }
        append_disabled_info(menu, oss.str());
    }

    {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1)
            << "Drift: " << std::showpos << t.drift_ppm << std::noshowpos << " ppm"
            << " | Err: " << t.iso_errors
            << " | Underruns: " << t.underruns
            << " | CapGlitch: " << t.cap_glitches
            << " | Overruns: " << t.ring_overruns;
        append_disabled_info(menu, oss.str());
    }

    {
        std::ostringstream oss;
        oss << "Vol: ";
        if (!cfg_snap.volume_sync) {
            oss << "Fixed";
        } else if (t.vol_muted) {
            oss << "MUTE";
        } else if (t.active_rate > 0) {
            oss << t.vol_pct << "%";
        } else {
            oss << "Synced";
        }
        append_disabled_info(menu, oss.str());
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    // DAC Device submenu
    HMENU dac_menu = CreatePopupMenu();
    if (dac_menu) {
        AppendMenuW(dac_menu, MF_STRING | (cfg_snap.auto_select_dac ? MF_CHECKED : 0),
                    IDM_DAC_AUTO, L"Auto-Select Connected DAC");
        AppendMenuW(dac_menu, MF_SEPARATOR, 0, nullptr);
        if (choices.empty()) {
            append_disabled_info(dac_menu, "No UAC2 DACs detected");
        } else {
            for (size_t i = 0; i < choices.size() && i < 32; ++i) {
                const auto& m = choices[i];
                std::ostringstream item_ss;
                item_ss << m.name << " [" << format_vid_pid_hex(m.vid, m.pid)
                        << " " << format_mi_str(m.mi) << "] ";
                if (m.connected) {
                    item_ss << (m.ready ? "(Ready)" : "(Bind libusbK)");
                } else {
                    item_ss << "(Offline)";
                }
                const bool checked = !cfg_snap.auto_select_dac &&
                                     cfg_snap.vid == m.vid && cfg_snap.pid == m.pid;
                std::wstring witem = echoa::utf8_to_wide(item_ss.str());
                AppendMenuW(dac_menu, MF_STRING | (checked ? MF_CHECKED : 0),
                            IDM_DAC_ITEM_BASE + static_cast<UINT>(i), witem.c_str());
            }
        }
        AppendMenuW(dac_menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(dac_menu, MF_STRING, IDM_OPEN_CONFIGURATOR, L"Open DAC Configurator...");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(dac_menu), L"DAC Device");
    }

    // Input Cable submenu
    {
        bool has_normal_cable = false;
        bool has_hifi_cable = false;
        for (const auto& dev : echoa::WasapiCapture::list_devices()) {
            if (!dev.is_capture) {
                continue;
            }
            if (contains_ci_w(dev.name, L"hi-fi cable output") || contains_ci_w(dev.name, L"hi-fi")) {
                has_hifi_cable = true;
            } else if (contains_ci_w(dev.name, L"cable output")) {
                has_normal_cable = true;
            }
        }
        const bool is_hifi = is_hifi_input_name(cfg_snap.input);
        HMENU input_menu = CreatePopupMenu();
        if (input_menu) {
            AppendMenuW(input_menu, MF_STRING | (!is_hifi ? MF_CHECKED : 0),
                        IDM_INPUT_NORMAL,
                        has_normal_cable ? L"Normal (VB-Cable)" : L"Normal (VB-Cable - not detected)");
            AppendMenuW(input_menu, MF_STRING | (is_hifi ? MF_CHECKED : 0),
                        IDM_INPUT_HIFI,
                        has_hifi_cable ? L"Hi-Fi Cable (Bit-Perfect / 384 kHz)" : L"Hi-Fi Cable (not installed)");
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(input_menu), L"Input Cable");
        }
    }

    // Sample Rate submenu
    HMENU rate_menu = CreatePopupMenu();
    if (rate_menu) {
        AppendMenuW(rate_menu, MF_STRING | (cfg_snap.rate == 0 ? MF_CHECKED : 0),
                    IDM_RATE_AUTO, L"Auto (Match Windows)");
        AppendMenuW(rate_menu, MF_STRING | (cfg_snap.rate == 48000 ? MF_CHECKED : 0),
                    IDM_RATE_48000, L"48,000 Hz");
        AppendMenuW(rate_menu, MF_STRING | (cfg_snap.rate == 96000 ? MF_CHECKED : 0),
                    IDM_RATE_96000, L"96,000 Hz");
        AppendMenuW(rate_menu, MF_STRING | (cfg_snap.rate == 192000 ? MF_CHECKED : 0),
                    IDM_RATE_192000, L"192,000 Hz");
        AppendMenuW(rate_menu, MF_STRING | (cfg_snap.rate == 384000 ? MF_CHECKED : 0),
                    IDM_RATE_384000, L"384,000 Hz (Hi-Fi)");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(rate_menu), L"Sample Rate");
    }

    // Buffer Size submenu
    HMENU buf_menu = CreatePopupMenu();
    if (buf_menu) {
        const bool is_adaptive = cfg_snap.adaptive_buffer;
        AppendMenuW(buf_menu, MF_STRING | (is_adaptive ? MF_CHECKED : 0),
                    IDM_BUF_ADAPTIVE, L"Auto (Adaptive 16-48 ms)");
        AppendMenuW(buf_menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(buf_menu, MF_STRING | (!is_adaptive && cfg_snap.buffer_ms == 8 ? MF_CHECKED : 0),
                    IDM_BUF_8, L"8 ms (Low Latency)");
        AppendMenuW(buf_menu, MF_STRING | (!is_adaptive && cfg_snap.buffer_ms == 16 ? MF_CHECKED : 0),
                    IDM_BUF_16, L"16 ms (Balanced)");
        AppendMenuW(buf_menu, MF_STRING | (!is_adaptive && cfg_snap.buffer_ms == 24 ? MF_CHECKED : 0),
                    IDM_BUF_24, L"24 ms (High Stability)");
        AppendMenuW(buf_menu, MF_STRING | (!is_adaptive && cfg_snap.buffer_ms == 32 ? MF_CHECKED : 0),
                    IDM_BUF_32, L"32 ms (Extra Safe)");
        AppendMenuW(buf_menu, MF_STRING | (!is_adaptive && cfg_snap.buffer_ms == 48 ? MF_CHECKED : 0),
                    IDM_BUF_48, L"48 ms (Max Stability)");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(buf_menu), L"Buffer Size");
    }

    AppendMenuW(menu, MF_STRING | (cfg_snap.volume_sync ? MF_CHECKED : 0),
                IDM_TOGGLE_VOL_SYNC, L"Sync Windows Volume");

    AppendMenuW(menu, MF_STRING, IDM_TOGGLE_PAUSE,
                is_paused ? L"Resume Streaming" : L"Pause Streaming");

    const bool startup_on = echoa::is_startup_enabled();
    AppendMenuW(menu, MF_STRING | (startup_on ? MF_CHECKED : 0),
                IDM_TOGGLE_STARTUP, L"Start with Windows");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_LOG, L"Open Log File");
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                   pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);

    DestroyMenu(menu);
}

void handle_menu_command(HWND hwnd, AppState& app, UINT cmd) {
    auto update_cfg = [&](auto&& mutator) {
        echoa::TrayConfig copy;
        {
            std::lock_guard<std::mutex> lock(app.mtx);
            mutator(app.cfg);
            ++app.config_gen;
            copy = app.cfg;
        }
        echoa::save_tray_config(app.config_path, copy);
        app.cv.notify_all();
    };

    if (cmd >= IDM_DAC_ITEM_BASE && cmd < IDM_DAC_ITEM_BASE + 64) {
        const size_t idx = static_cast<size_t>(cmd - IDM_DAC_ITEM_BASE);
        MenuDacChoice picked;
        bool valid = false;
        {
            std::lock_guard<std::mutex> lock(app.mtx);
            if (idx < app.menu_dacs.size()) {
                picked = app.menu_dacs[idx];
                valid = true;
            }
        }
        if (valid) {
            update_cfg([&](echoa::TrayConfig& c) {
                c.auto_select_dac = false;
                c.vid = picked.vid;
                c.pid = picked.pid;
                c.mi = picked.mi;
            });
            echoa::append_tray_log(
                app.log_path,
                "Config updated: manual DAC -> " + picked.name + " (" +
                format_vid_pid_hex(picked.vid, picked.pid) + " " + format_mi_str(picked.mi) + ")");
        }
        return;
    }

    switch (cmd) {
        case IDM_DAC_AUTO:
            update_cfg([](echoa::TrayConfig& c) { c.auto_select_dac = true; });
            echoa::append_tray_log(app.log_path, "Config updated: DAC Auto-Select enabled.");
            break;
        case IDM_OPEN_CONFIGURATOR: {
            const std::wstring cfg_exe = get_exe_dir() + L"\\antipop_dac_configurator.exe";
            if (GetFileAttributesW(cfg_exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
                MessageBoxW(hwnd,
                            L"antipop_dac_configurator.exe was not found in the application folder.",
                            L"Anti-Pop Adaptive DAC Tray", MB_ICONWARNING | MB_OK);
            } else {
                ShellExecuteW(hwnd, L"open", cfg_exe.c_str(), nullptr,
                              get_exe_dir().c_str(), SW_SHOWNORMAL);
            }
            break;
        }
        case IDM_RATE_AUTO:
            update_cfg([](echoa::TrayConfig& c) { c.rate = 0; });
            echoa::append_tray_log(app.log_path, "Config updated: rate=0 (Auto)");
            break;
        case IDM_RATE_48000:
            update_cfg([](echoa::TrayConfig& c) { c.rate = 48000; });
            echoa::append_tray_log(app.log_path, "Config updated: rate=48000");
            break;
        case IDM_RATE_96000:
            update_cfg([](echoa::TrayConfig& c) { c.rate = 96000; });
            echoa::append_tray_log(app.log_path, "Config updated: rate=96000");
            break;
        case IDM_RATE_192000:
            update_cfg([](echoa::TrayConfig& c) { c.rate = 192000; });
            echoa::append_tray_log(app.log_path, "Config updated: rate=192000");
            break;
        case IDM_RATE_384000:
            update_cfg([](echoa::TrayConfig& c) { c.rate = 384000; });
            echoa::append_tray_log(app.log_path, "Config updated: rate=384000");
            break;
        case IDM_INPUT_NORMAL:
            update_cfg([](echoa::TrayConfig& c) { c.input = "CABLE Output"; });
            echoa::append_tray_log(app.log_path, "Config updated: input=CABLE Output (Normal)");
            break;
        case IDM_INPUT_HIFI:
            update_cfg([](echoa::TrayConfig& c) { c.input = "Hi-Fi Cable Output"; });
            echoa::append_tray_log(app.log_path, "Config updated: input=Hi-Fi Cable Output (Hi-Fi)");
            break;
        case IDM_BUF_ADAPTIVE:
            update_cfg([](echoa::TrayConfig& c) { c.adaptive_buffer = true; c.buffer_ms = 16; });
            echoa::append_tray_log(app.log_path, "Config updated: buffer=Adaptive (16-48 ms)");
            break;
        case IDM_BUF_8:
            update_cfg([](echoa::TrayConfig& c) { c.adaptive_buffer = false; c.buffer_ms = 8; });
            echoa::append_tray_log(app.log_path, "Config updated: buffer_ms=8 (Fixed)");
            break;
        case IDM_BUF_16:
            update_cfg([](echoa::TrayConfig& c) { c.adaptive_buffer = false; c.buffer_ms = 16; });
            echoa::append_tray_log(app.log_path, "Config updated: buffer_ms=16 (Fixed)");
            break;
        case IDM_BUF_24:
            update_cfg([](echoa::TrayConfig& c) { c.adaptive_buffer = false; c.buffer_ms = 24; });
            echoa::append_tray_log(app.log_path, "Config updated: buffer_ms=24 (Fixed)");
            break;
        case IDM_BUF_32:
            update_cfg([](echoa::TrayConfig& c) { c.adaptive_buffer = false; c.buffer_ms = 32; });
            echoa::append_tray_log(app.log_path, "Config updated: buffer_ms=32 (Fixed)");
            break;
        case IDM_BUF_48:
            update_cfg([](echoa::TrayConfig& c) { c.adaptive_buffer = false; c.buffer_ms = 48; });
            echoa::append_tray_log(app.log_path, "Config updated: buffer_ms=48 (Fixed)");
            break;
        case IDM_TOGGLE_VOL_SYNC:
            update_cfg([](echoa::TrayConfig& c) { c.volume_sync = !c.volume_sync; });
            echoa::append_tray_log(app.log_path, "Config updated: toggled volume_sync");
            break;
        case IDM_TOGGLE_PAUSE: {
            bool now_paused = false;
            {
                std::lock_guard<std::mutex> lock(app.mtx);
                app.paused = !app.paused;
                now_paused = app.paused;
            }
            app.cv.notify_all();
            echoa::append_tray_log(app.log_path, now_paused ? "User paused streaming." : "User resumed streaming.");
            break;
        }
        case IDM_TOGGLE_STARTUP: {
            const bool target_enable = !echoa::is_startup_enabled();
            const std::wstring exe_path = get_current_exe_path();
            std::string reg_err;
            if (!echoa::set_startup_enabled(target_enable, exe_path, reg_err)) {
                echoa::append_tray_log(app.log_path, "Start with Windows failed: " + reg_err);
                std::wstring msg = echoa::utf8_to_wide("Failed to update Start with Windows setting:\n" + reg_err);
                MessageBoxW(hwnd, msg.c_str(), L"Anti-Pop Adaptive DAC Tray", MB_ICONERROR | MB_OK);
            } else {
                echoa::append_tray_log(
                    app.log_path,
                    std::string("Start with Windows ") + (target_enable ? "enabled." : "disabled."));
            }
            break;
        }
        case IDM_OPEN_LOG: {
            if (GetFileAttributesW(app.log_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                echoa::append_tray_log(app.log_path, "Anti-Pop Adaptive DAC Tray log opened.");
            }
            ShellExecuteW(hwnd, L"open", app.log_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case IDM_EXIT:
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            break;
        default:
            break;
    }
}

LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<AppState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (!app) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (app->msg_taskbar_created != 0 && msg == app->msg_taskbar_created) {
        echoa::append_tray_log(app->log_path, "TaskbarCreated received; re-adding tray icon.");
        update_tray_icon(*app, true);
        return 0;
    }

    if (app->msg_reload_config != 0 && msg == app->msg_reload_config) {
        echoa::TrayConfig loaded;
        if (echoa::load_tray_config(app->config_path, loaded)) {
            {
                std::lock_guard<std::mutex> lock(app->mtx);
                app->cfg = std::move(loaded);
                app->paused = false;
                ++app->config_gen;
                app->device_event = true;
            }
            app->cv.notify_all();
            echoa::append_tray_log(app->log_path, "Reloaded config from Configurator IPC.");
        }
        return 1;
    }

    if (app->msg_release_usb != 0 && msg == app->msg_release_usb) {
        echoa::append_tray_log(app->log_path, "USB release requested by Configurator; pausing stream.");
        {
            std::lock_guard<std::mutex> lock(app->mtx);
            app->paused = true;
            ++app->config_gen;
        }
        app->cv.notify_all();
        app->wait_usb_idle(2500);
        return 1;
    }

    switch (msg) {
        case WM_CREATE:
            app->hwnd = hwnd;
            app->msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
            update_tray_icon(*app, true);
            return 0;

        case WM_TRAY_UPDATE:
            update_tray_icon(*app, false);
            return 0;

        case WM_TRAYICON:
            if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                show_context_menu(hwnd, *app);
                return 0;
            }
            return 0;

        case WM_COMMAND:
            handle_menu_command(hwnd, *app, LOWORD(wParam));
            return 0;

        case WM_DEVICECHANGE:
            if (wParam == DBT_DEVNODES_CHANGED ||
                wParam == DBT_DEVICEARRIVAL ||
                wParam == DBT_DEVICEREMOVECOMPLETE) {
                app->notify_device_change();
            }
            return TRUE;

        case WM_POWERBROADCAST:
            if (wParam == PBT_APMSUSPEND) {
                echoa::append_tray_log(app->log_path, "PBT_APMSUSPEND received; stopping USB cleanly.");
                app->set_suspended(true);
                app->wait_usb_idle(2000);
                return TRUE;
            }
            if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                echoa::append_tray_log(app->log_path, "Power resume received; triggering reconnect.");
                app->set_suspended(false);
                return TRUE;
            }
            return TRUE;

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wParam) {
                DestroyWindow(hwnd);
            }
            return 0;

        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            app->request_quit();
            if (app->supervisor_thread.joinable()) {
                app->supervisor_thread.join();
            }
            if (app->tray_added) {
                Shell_NotifyIconW(NIM_DELETE, &app->nid);
                app->tray_added = false;
            }
            app->icons.destroy();
            app->hwnd = nullptr;
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int run_self_test() {
    wchar_t tmp_dir[MAX_PATH]{};
    DWORD tmp_len = GetTempPathW(MAX_PATH, tmp_dir);
    if (tmp_len == 0 || tmp_len >= MAX_PATH) {
        return 1;
    }
    const std::wstring tmp_cfg =
        std::wstring(tmp_dir) + L"antipop_tray_selftest_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    DeleteFileW(tmp_cfg.c_str());

    echoa::TrayConfig out_cfg;
    out_cfg.vid = 0x3302;
    out_cfg.pid = 0x12C5;
    out_cfg.mi = 0;
    out_cfg.auto_select_dac = true;
    out_cfg.rate = 96000;
    out_cfg.buffer_ms = 24;
    out_cfg.urb_ms = 2;
    out_cfg.volume_db = -1.5f;
    out_cfg.volume_sync = false;
    out_cfg.input = "CABLE Output";

    if (!echoa::save_tray_config(tmp_cfg, out_cfg)) {
        DeleteFileW(tmp_cfg.c_str());
        return 1;
    }
    echoa::TrayConfig in_cfg;
    if (!echoa::load_tray_config(tmp_cfg, in_cfg)) {
        DeleteFileW(tmp_cfg.c_str());
        return 1;
    }
    DeleteFileW(tmp_cfg.c_str());

    if (in_cfg.vid != out_cfg.vid || in_cfg.pid != out_cfg.pid || in_cfg.mi != out_cfg.mi ||
        in_cfg.rate != out_cfg.rate || in_cfg.buffer_ms != out_cfg.buffer_ms ||
        in_cfg.volume_sync != out_cfg.volume_sync || in_cfg.input != out_cfg.input) {
        return 1;
    }

    StatusIconSet icons;
    if (!icons.create()) {
        return 1;
    }
    auto verify_icon_size = [](HICON icon, int expected) -> bool {
        ICONINFO ii{};
        if (!GetIconInfo(icon, &ii)) {
            return false;
        }
        BITMAP bm{};
        bool ok = (GetObjectW(ii.hbmColor, sizeof(bm), &bm) == sizeof(bm)) &&
                  (bm.bmWidth == expected) && (bm.bmHeight == expected);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        return ok;
    };
    if (!verify_icon_size(icons.green_16, 16) ||
        !verify_icon_size(icons.amber_16, 16) ||
        !verify_icon_size(icons.red_16, 16) ||
        !verify_icon_size(icons.green_32, 32) ||
        !verify_icon_size(icons.amber_32, 32) ||
        !verify_icon_size(icons.red_32, 32)) {
        icons.destroy();
        return 1;
    }
    icons.destroy();

    (void)echoa::is_startup_enabled();

    HANDLE test_mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    if (!test_mutex) {
        return 1;
    }
    CloseHandle(test_mutex);

    return 0;
}

bool has_self_test_flag() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return false;
    }
    bool found = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--self-test") == 0) {
            found = true;
            break;
        }
    }
    LocalFree(argv);
    return found;
}

} // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, LPSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    if (has_self_test_flag()) {
        return run_self_test();
    }

    HANDLE single_mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    if (!single_mutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(single_mutex);
        return 0;
    }

    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    disable_process_power_throttling();
    TimerResolutionGuard timer_res_guard(1);

    AppState app;
    app.config_path = echoa::get_default_config_path();
    app.log_path = echoa::get_default_log_path();
    app.msg_reload_config = RegisterWindowMessageW(L"AntiPopDacReloadConfig");
    app.msg_release_usb = RegisterWindowMessageW(L"AntiPopDacReleaseUsb");

    const bool migrated = echoa::migrate_legacy_config_if_needed(
        app.config_path, echoa::get_legacy_config_path());
    if (!echoa::load_tray_config(app.config_path, app.cfg)) {
        echoa::save_tray_config(app.config_path, app.cfg);
    }
    migrate_legacy_startup_entry_if_present(get_current_exe_path());

    if (!app.icons.create()) {
        echoa::append_tray_log(app.log_path, "Fatal: failed to create status icons.");
        CloseHandle(single_mutex);
        return 1;
    }

    echoa::append_tray_log(app.log_path, "Anti-Pop Adaptive DAC Tray starting.");
    if (migrated) {
        echoa::append_tray_log(app.log_path, "Migrated legacy EchoAUac2 config to %LOCALAPPDATA%\\AntiPopDac.");
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kWindowClassName;
    wc.hIcon = app.icons.amber_32;
    wc.hIconSm = app.icons.amber_16;
    if (!RegisterClassExW(&wc)) {
        echoa::append_tray_log(app.log_path, "Fatal: RegisterClassExW failed.");
        app.icons.destroy();
        CloseHandle(single_mutex);
        return 1;
    }

    HWND hwnd = CreateWindowExW(
        0,
        kWindowClassName,
        L"Anti-Pop Adaptive DAC Tray",
        WS_OVERLAPPEDWINDOW,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        hInstance,
        &app);
    if (!hwnd) {
        echoa::append_tray_log(app.log_path, "Fatal: CreateWindowExW failed.");
        app.icons.destroy();
        UnregisterClassW(kWindowClassName, hInstance);
        CloseHandle(single_mutex);
        return 1;
    }

    app.supervisor_thread = std::thread(supervisor_main, &app);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    app.request_quit();
    if (app.supervisor_thread.joinable()) {
        app.supervisor_thread.join();
    }
    app.icons.destroy();
    UnregisterClassW(kWindowClassName, hInstance);
    echoa::append_tray_log(app.log_path, "Anti-Pop Adaptive DAC Tray exited cleanly.");
    CloseHandle(single_mutex);
    return static_cast<int>(msg.wParam);
}
