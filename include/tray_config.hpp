#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace echoa {

struct DacProfile {
    std::string name;
    uint16_t vid = 0;
    uint16_t pid = 0;
    int16_t mi = -1;
    bool enabled = true;
};

struct TrayConfig {
    uint16_t vid = 0;
    uint16_t pid = 0;
    int16_t mi = -1;
    bool auto_select_dac = true;
    uint32_t rate = 0; // 0 = Auto match Windows
    uint32_t buffer_ms = 16;
    uint32_t urb_ms = 2;
    float volume_db = 0.0f;
    bool volume_sync = true;
    bool adaptive_buffer = true;
    std::string input = "CABLE Output";
    std::vector<DacProfile> profiles;
};

std::string wide_to_utf8(const std::wstring& w);
std::wstring utf8_to_wide(const std::string& s);

/// Returns %LOCALAPPDATA%\AntiPopDac, creating the directory if needed.
std::wstring get_app_data_dir();

/// Returns %LOCALAPPDATA%\AntiPopDac\config.ini.
std::wstring get_default_config_path();

/// Returns %LOCALAPPDATA%\AntiPopDac\antipop_dac_tray.log.
std::wstring get_default_log_path();

/// Returns %LOCALAPPDATA%\AntiPopDac\tools, creating the directory if needed.
std::wstring get_tools_dir();

/// Returns %LOCALAPPDATA%\EchoAUac2\config.ini (legacy v0.1 location).
std::wstring get_legacy_config_path();

/// Migrates legacy EchoAUac2 INI into new_cfg_path when new_cfg_path does not exist yet
/// and legacy_cfg_path exists. Returns true if migration created new_cfg_path.
bool migrate_legacy_config_if_needed(const std::wstring& new_cfg_path, const std::wstring& legacy_cfg_path);

/// Loads INI configuration into cfg (always initializes cfg to defaults first).
/// Returns true if the file existed and was read, false if missing/unreadable.
/// Individual malformed lines or invalid values are ignored, preserving defaults.
bool load_tray_config(const std::wstring& path, TrayConfig& cfg);

/// Saves cfg as a clean INI file at path, creating parent directories if needed.
bool save_tray_config(const std::wstring& path, const TrayConfig& cfg);

/// Returns true if HKCU\Software\Microsoft\Windows\CurrentVersion\Run\AntiPopDacTray is set.
bool is_startup_enabled();

/// Writes quoted exe_path to HKCU\...\Run\AntiPopDacTray when enable is true,
/// or deletes the value when enable is false. Also cleans up legacy EchoAUac2Tray.
bool set_startup_enabled(bool enable, const std::wstring& exe_path, std::string& err);

/// Thread-safe bounded/rolling file logger (rotates at ~512 KB to <path>.1).
void append_tray_log(const std::wstring& path, const std::string& line);

} // namespace echoa
