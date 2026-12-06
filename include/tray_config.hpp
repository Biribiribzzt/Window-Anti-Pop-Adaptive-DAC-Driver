#pragma once

#include <cstdint>
#include <string>

namespace echoa {

struct TrayConfig {
    uint16_t vid = 0x3302;
    uint16_t pid = 0x12C5;
    uint32_t rate = 0; // 0 = Auto match Windows
    uint32_t buffer_ms = 16;
    uint32_t urb_ms = 2;
    float volume_db = 0.0f;
    bool volume_sync = true;
    bool adaptive_buffer = true;
    std::string input = "CABLE Output";
};

std::string wide_to_utf8(const std::wstring& w);
std::wstring utf8_to_wide(const std::string& s);

/// Returns %LOCALAPPDATA%\EchoAUac2, creating the directory if needed.
std::wstring get_app_data_dir();

/// Returns %LOCALAPPDATA%\EchoAUac2\config.ini.
std::wstring get_default_config_path();

/// Returns %LOCALAPPDATA%\EchoAUac2\echoa_tray.log.
std::wstring get_default_log_path();

/// Loads INI configuration into cfg (always initializes cfg to defaults first).
/// Returns true if the file existed and was read, false if missing/unreadable.
/// Individual malformed lines or invalid values are ignored, preserving defaults.
bool load_tray_config(const std::wstring& path, TrayConfig& cfg);

/// Saves cfg as a clean INI file at path, creating parent directories if needed.
bool save_tray_config(const std::wstring& path, const TrayConfig& cfg);

/// Returns true if HKCU\Software\Microsoft\Windows\CurrentVersion\Run\EchoAUac2Tray is set.
bool is_startup_enabled();

/// Writes quoted exe_path to HKCU\...\Run\EchoAUac2Tray when enable is true,
/// or deletes the value when enable is false.
bool set_startup_enabled(bool enable, const std::wstring& exe_path, std::string& err);

/// Thread-safe bounded/rolling file logger (rotates at ~512 KB to <path>.1).
void append_tray_log(const std::wstring& path, const std::string& line);

} // namespace echoa
