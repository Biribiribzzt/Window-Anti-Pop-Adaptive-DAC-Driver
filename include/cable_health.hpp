#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace echoa {

enum class CableStatus {
    NotInstalled,
    Disabled,
    Ready
};

struct CablePairStatus {
    std::string label;
    CableStatus status = CableStatus::NotInstalled;
    uint32_t render_rate_hz = 0;
    uint32_t capture_rate_hz = 0;
    bool render_present = false;
    bool capture_present = false;
    bool render_active = false;
    bool capture_active = false;
    bool is_default_playback = false;
    bool rate_mismatch = false;
    std::string detail;
};

struct CableHealthReport {
    CablePairStatus normal_cable;
    CablePairStatus hifi_cable;
    std::string default_playback_name;
    std::vector<std::string> warnings;

    bool any_ready() const;
    std::string summary_line() const;
};

/// Inspects VB-Audio Virtual Cable and Hi-Fi Cable status (installed, enabled, default playback, mix sample rates).
CableHealthReport inspect_virtual_cables();

/// Launches a user-downloaded .exe or .zip VB-Audio Cable installer elevated via UAC.
bool launch_downloaded_cable_installer(const std::wstring& file_path, std::string& err);

} // namespace echoa
