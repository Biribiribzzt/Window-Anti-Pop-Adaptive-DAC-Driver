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
    uint32_t fifo_samples = 0;  // VB-Cable / Hi-Fi Cable driver Max Latency / FIFO samples (0 if unknown)
    double fifo_ms = 0.0;
    bool low_fifo_warning = false;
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

struct UsbPowerHealth {
    bool queried = false;
    bool ac_selective_suspend_enabled = false;
    bool dc_selective_suspend_enabled = false;
    std::string detail;
};

/// Queries Windows USB Selective Suspend AC/DC state for the active power scheme.
UsbPowerHealth query_usb_selective_suspend();

/// Disables Windows USB Selective Suspend (AC + DC) on the active power scheme and applies it.
bool disable_usb_selective_suspend(std::string& detail_out, std::string& err);

} // namespace echoa
