#pragma once

#include "uac2_descriptors.hpp"

#include <string>

namespace echoa {

enum class BindOutcome {
    Success,
    HelperMissing,
    UserCancelled,
    Failed
};

/// Searches <exe_dir>\wdi-simple.exe, <exe_dir>\tools\wdi-simple.exe, and
/// %LOCALAPPDATA%\AntiPopDac\tools\wdi-simple.exe. Returns empty string if not found.
std::wstring find_wdi_simple_path();

/// Binds WHQL libusbK strictly to the target DAC's UAC2 audio interface using wdi-simple.exe
/// with UAC elevation. Never touches HID interfaces or composite parent USBCCGP.
BindOutcome bind_dac_libusbk(const Uac2DeviceRecord& dev, std::string& details, std::string& err);

/// Downloads zadig-2.9.exe (via WinHTTP) to %LOCALAPPDATA%\AntiPopDac\tools\zadig.exe if missing,
/// then launches it elevated.
bool download_and_launch_zadig(std::wstring& downloaded_path, std::string& err);

/// Worker executed when elevated: deletes oem*.inf (if applicable), removes device node, and
/// triggers PnP rescan via pnputil.exe.
bool restore_dac_usbaudio2_elevated_worker(
    const std::wstring& instance_id,
    const std::wstring& oem_inf,
    std::string& log_out,
    std::string& err);

/// Restores a DAC's interface back to inbox Windows usbaudio2.sys (elevating self via --elevated-restore
/// if not currently running as Administrator).
BindOutcome restore_dac_usbaudio2(const Uac2DeviceRecord& dev, std::string& details, std::string& err);

} // namespace echoa
