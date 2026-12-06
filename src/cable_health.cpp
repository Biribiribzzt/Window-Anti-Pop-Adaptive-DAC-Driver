#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <shellapi.h>

#include "cable_health.hpp"
#include "tray_config.hpp"

#include <algorithm>
#include <cwctype>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace echoa {

namespace {

constexpr PROPERTYKEY kPkeyFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14
};

constexpr GUID kClsidMmDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}
};

constexpr GUID kIidImmDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}
};

constexpr GUID kIidIAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}
};

class ComInitGuard {
public:
    explicit ComInitGuard(DWORD coinit = COINIT_APARTMENTTHREADED) {
        hr_ = CoInitializeEx(nullptr, coinit);
        should_uninit_ = (hr_ == S_OK || hr_ == S_FALSE);
    }
    ~ComInitGuard() {
        if (should_uninit_) {
            CoUninitialize();
        }
    }
    bool ok() const {
        return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT hr_{E_FAIL};
    bool should_uninit_{false};
};

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    void reset(T* p = nullptr) {
        if (ptr_) {
            ptr_->Release();
        }
        ptr_ = p;
    }
    T* get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    T** put() {
        reset();
        return &ptr_;
    }
    explicit operator bool() const { return ptr_ != nullptr; }

private:
    T* ptr_{nullptr};
};

std::wstring to_lower_w(std::wstring s) {
    for (wchar_t& wc : s) {
        wc = static_cast<wchar_t>(std::towlower(wc));
    }
    return s;
}

std::wstring get_device_name(IMMDevice* dev) {
    if (!dev) {
        return {};
    }
    ComPtr<IPropertyStore> props;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, props.put())) || !props) {
        return {};
    }
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    std::wstring name;
    if (SUCCEEDED(props->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        name = pv.pwszVal;
    }
    PropVariantClear(&pv);
    return name;
}

uint32_t query_mix_rate(IMMDevice* dev) {
    if (!dev) {
        return 0;
    }
    ComPtr<IAudioClient> client;
    if (FAILED(dev->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.put()))) || !client) {
        return 0;
    }
    WAVEFORMATEX* wf = nullptr;
    if (FAILED(client->GetMixFormat(&wf)) || !wf) {
        return 0;
    }
    uint32_t rate = static_cast<uint32_t>(wf->nSamplesPerSec);
    CoTaskMemFree(wf);
    return rate;
}

void inspect_flow(
    IMMDeviceEnumerator* enumerator,
    EDataFlow flow,
    const std::wstring& default_render_id,
    CablePairStatus& normal,
    CablePairStatus& hifi)
{
    ComPtr<IMMDeviceCollection> coll;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATEMASK_ALL, coll.put())) || !coll) {
        return;
    }
    UINT count = 0;
    if (FAILED(coll->GetCount(&count))) {
        return;
    }

    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(coll->Item(i, dev.put())) || !dev) {
            continue;
        }
        DWORD state = 0;
        if (FAILED(dev->GetState(&state))) {
            continue;
        }
        if (state != DEVICE_STATE_ACTIVE && state != DEVICE_STATE_DISABLED) {
            continue;
        }

        const std::wstring name_w = get_device_name(dev.get());
        const std::wstring lower = to_lower_w(name_w);

        bool is_hifi = false;
        bool is_normal = false;
        if (flow == eRender) {
            if (lower.find(L"hi-fi cable input") != std::wstring::npos) {
                is_hifi = true;
            } else if (lower.find(L"cable input") != std::wstring::npos &&
                       lower.find(L"hi-fi") == std::wstring::npos) {
                is_normal = true;
            }
        } else {
            if (lower.find(L"hi-fi cable output") != std::wstring::npos) {
                is_hifi = true;
            } else if (lower.find(L"cable output") != std::wstring::npos &&
                       lower.find(L"hi-fi") == std::wstring::npos) {
                is_normal = true;
            }
        }

        if (!is_hifi && !is_normal) {
            continue;
        }

        CablePairStatus& target = is_hifi ? hifi : normal;
        const bool active = (state == DEVICE_STATE_ACTIVE);
        uint32_t rate = active ? query_mix_rate(dev.get()) : 0;

        if (flow == eRender) {
            target.render_present = true;
            if (active) {
                target.render_active = true;
                if (rate > 0) {
                    target.render_rate_hz = rate;
                }
            }
            LPWSTR raw_id = nullptr;
            if (SUCCEEDED(dev->GetId(&raw_id)) && raw_id) {
                if (!default_render_id.empty() && _wcsicmp(raw_id, default_render_id.c_str()) == 0) {
                    target.is_default_playback = true;
                }
                CoTaskMemFree(raw_id);
            }
        } else {
            target.capture_present = true;
            if (active) {
                target.capture_active = true;
                if (rate > 0) {
                    target.capture_rate_hz = rate;
                }
            }
        }
    }
}

void finalize_pair_status(CablePairStatus& st) {
    if (!st.render_present && !st.capture_present) {
        st.status = CableStatus::NotInstalled;
        st.detail = "Not installed";
        return;
    }
    if (!st.render_active || !st.capture_active) {
        st.status = CableStatus::Disabled;
        if (st.render_present && st.capture_present) {
            st.detail = "Installed, but endpoint disabled in Sound settings (mmsys.cpl)";
        } else {
            st.detail = "Partially installed / missing endpoint";
        }
        return;
    }

    st.status = CableStatus::Ready;
    st.rate_mismatch = (st.render_rate_hz > 0 && st.capture_rate_hz > 0 && st.render_rate_hz != st.capture_rate_hz);
    const uint32_t active_rate = std::max(st.capture_rate_hz, st.render_rate_hz);
    if (st.fifo_samples > 0 && active_rate > 0) {
        st.fifo_ms = (static_cast<double>(st.fifo_samples) * 1000.0) / static_cast<double>(active_rate);
        st.low_fifo_warning = (st.fifo_ms < 30.0);
    }

    std::ostringstream oss;
    oss << "Ready (Render " << (st.render_rate_hz / 1000) << " kHz / Capture "
        << (st.capture_rate_hz / 1000) << " kHz";
    if (st.is_default_playback) {
        oss << ", Default Playback";
    }
    if (st.fifo_samples > 0) {
        oss << ", FIFO " << st.fifo_samples << " smpl";
        if (st.fifo_ms > 0.0) {
            oss << " (" << std::fixed << std::setprecision(1) << st.fifo_ms << " ms)";
        }
    }
    oss << ")";
    if (st.rate_mismatch) {
        oss << " [RATE MISMATCH]";
    }
    if (st.low_fifo_warning) {
        oss << " [LOW FIFO <30ms]";
    }
    st.detail = oss.str();
}

uint32_t read_reg_dword_hklm(const wchar_t* subkey, const wchar_t* value_name) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS ||
        !hKey) {
        return 0;
    }
    DWORD type = 0;
    DWORD data = 0;
    DWORD size = sizeof(data);
    LONG rc = RegQueryValueExW(hKey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&data), &size);
    RegCloseKey(hKey);
    if (rc == ERROR_SUCCESS && type == REG_DWORD && size == sizeof(DWORD)) {
        return static_cast<uint32_t>(data);
    }
    return 0;
}

} // namespace

bool CableHealthReport::any_ready() const {
    return normal_cable.status == CableStatus::Ready || hifi_cable.status == CableStatus::Ready;
}

std::string CableHealthReport::summary_line() const {
    std::ostringstream oss;
    oss << "VB-Cable: " << normal_cable.detail << " | Hi-Fi Cable: " << hifi_cable.detail;
    return oss.str();
}

CableHealthReport inspect_virtual_cables() {
    CableHealthReport rep;
    rep.normal_cable.label = "VB-Audio Virtual Cable";
    rep.hifi_cable.label = "VB-Audio Hi-Fi Cable";

    ComInitGuard com;
    if (!com.ok()) {
        rep.warnings.push_back("Failed to initialize COM for audio endpoint check.");
        finalize_pair_status(rep.normal_cable);
        finalize_pair_status(rep.hifi_cable);
        return rep;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(
            kClsidMmDeviceEnumerator,
            nullptr,
            CLSCTX_ALL,
            kIidImmDeviceEnumerator,
            reinterpret_cast<void**>(enumerator.put()))) || !enumerator) {
        rep.warnings.push_back("Failed to create IMMDeviceEnumerator.");
        finalize_pair_status(rep.normal_cable);
        finalize_pair_status(rep.hifi_cable);
        return rep;
    }

    std::wstring default_render_id;
    {
        ComPtr<IMMDevice> def_dev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, def_dev.put())) && def_dev) {
            rep.default_playback_name = wide_to_utf8(get_device_name(def_dev.get()));
            LPWSTR raw_id = nullptr;
            if (SUCCEEDED(def_dev->GetId(&raw_id)) && raw_id) {
                default_render_id = raw_id;
                CoTaskMemFree(raw_id);
            }
        }
    }

    inspect_flow(enumerator.get(), eRender, default_render_id, rep.normal_cable, rep.hifi_cable);
    inspect_flow(enumerator.get(), eCapture, default_render_id, rep.normal_cable, rep.hifi_cable);

    rep.hifi_cable.fifo_samples = read_reg_dword_hklm(L"SOFTWARE\\VB-Audio\\Cable", L"VBAudioHFVAIO");

    finalize_pair_status(rep.normal_cable);
    finalize_pair_status(rep.hifi_cable);

    if (!rep.any_ready()) {
        if (rep.normal_cable.status == CableStatus::Disabled ||
            rep.hifi_cable.status == CableStatus::Disabled) {
            rep.warnings.push_back("A virtual cable is installed but disabled. Open mmsys.cpl -> Enable both Playback and Recording endpoints.");
        } else {
            rep.warnings.push_back("No active VB-Audio Virtual Cable detected. Download and install VB-Cable before streaming.");
        }
    } else {
        if (!rep.normal_cable.is_default_playback && !rep.hifi_cable.is_default_playback) {
            rep.warnings.push_back("Set CABLE Input (or Hi-Fi Cable Input) as Windows Default Playback to route desktop/game audio.");
        }
        if (rep.normal_cable.rate_mismatch) {
            rep.warnings.push_back("VB-Cable Render vs Capture sample rates do not match (" +
                                   std::to_string(rep.normal_cable.render_rate_hz) + " Hz vs " +
                                   std::to_string(rep.normal_cable.capture_rate_hz) + " Hz). Set both to the same Hz in mmsys.cpl.");
        }
        if (rep.hifi_cable.rate_mismatch) {
            rep.warnings.push_back("Hi-Fi Cable Render vs Capture sample rates do not match (" +
                                   std::to_string(rep.hifi_cable.render_rate_hz) + " Hz vs " +
                                   std::to_string(rep.hifi_cable.capture_rate_hz) + " Hz).");
        }
        if (rep.hifi_cable.low_fifo_warning) {
            const uint32_t active_rate = std::max(rep.hifi_cable.capture_rate_hz, rep.hifi_cable.render_rate_hz);
            std::ostringstream woss;
            woss << "Hi-Fi Cable FIFO is only " << rep.hifi_cable.fifo_samples
                 << " samples (" << std::fixed << std::setprecision(1) << rep.hifi_cable.fifo_ms
                 << " ms at " << (active_rate / 1000)
                 << " kHz). For 192/384 kHz, increase Hi-Fi Cable Control Panel -> Options -> Max Latency to 16384+ samples and reboot Windows.";
            rep.warnings.push_back(woss.str());
        }
    }

    return rep;
}

bool launch_downloaded_cable_installer(const std::wstring& file_path, std::string& err) {
    err.clear();
    if (file_path.empty() || GetFileAttributesW(file_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        err = "Installer file does not exist.";
        return false;
    }

    std::wstring lower = to_lower_w(file_path);
    if (lower.size() >= 4 && lower.substr(lower.size() - 4) == L".exe") {
        HINSTANCE rc = ShellExecuteW(nullptr, L"runas", file_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(rc) <= 32) {
            err = "Failed to launch installer executable (code " +
                  std::to_string(reinterpret_cast<INT_PTR>(rc)) + ").";
            return false;
        }
        return true;
    }

    if (lower.size() >= 4 && lower.substr(lower.size() - 4) == L".zip") {
        wchar_t tmp_dir[MAX_PATH]{};
        DWORD tlen = GetTempPathW(MAX_PATH, tmp_dir);
        if (tlen == 0 || tlen >= MAX_PATH) {
            err = "GetTempPathW failed.";
            return false;
        }
        std::wstring extract_dir = std::wstring(tmp_dir) + L"AntiPopVbCable_" +
                                   std::to_wstring(GetCurrentProcessId()) + L"_" +
                                   std::to_wstring(GetTickCount());

        std::wstring ps_cmd =
            L"powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive -LiteralPath '" +
            file_path + L"' -DestinationPath '" + extract_dir + L"' -Force\"";

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, ps_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) {
            err = "Failed to launch PowerShell Expand-Archive.";
            return false;
        }
        WaitForSingleObject(pi.hProcess, 60000);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        if (exit_code != 0) {
            err = "Failed to extract ZIP archive (Expand-Archive exit " + std::to_string(exit_code) + ").";
            return false;
        }

        // Find Setup_x64.exe or Setup.exe
        std::vector<std::wstring> search_dirs = {extract_dir};
        std::wstring found_setup;
        for (size_t idx = 0; idx < search_dirs.size() && found_setup.empty(); ++idx) {
            WIN32_FIND_DATAW fd{};
            HANDLE hFind = FindFirstFileW((search_dirs[idx] + L"\\*").c_str(), &fd);
            if (hFind == INVALID_HANDLE_VALUE) {
                continue;
            }
            std::wstring fallback_setup;
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
                    continue;
                }
                std::wstring full = search_dirs[idx] + L"\\" + fd.cFileName;
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    search_dirs.push_back(full);
                } else {
                    std::wstring fn_low = to_lower_w(fd.cFileName);
                    if (fn_low.find(L"setup_x64.exe") != std::wstring::npos) {
                        found_setup = full;
                        break;
                    }
                    if (fn_low.find(L"setup") != std::wstring::npos &&
                        fn_low.size() >= 4 && fn_low.substr(fn_low.size() - 4) == L".exe") {
                        fallback_setup = full;
                    }
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
            if (found_setup.empty() && !fallback_setup.empty()) {
                found_setup = fallback_setup;
            }
        }

        if (found_setup.empty()) {
            err = "Extracted ZIP, but could not locate Setup_x64.exe inside the archive.";
            return false;
        }

        HINSTANCE rc = ShellExecuteW(nullptr, L"runas", found_setup.c_str(), nullptr,
                                     extract_dir.c_str(), SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(rc) <= 32) {
            err = "Failed to launch extracted setup executable (code " +
                  std::to_string(reinterpret_cast<INT_PTR>(rc)) + ").";
            return false;
        }
        return true;
    }

    err = "Unsupported installer file type. Select the downloaded .zip or .exe installer.";
    return false;
}

} // namespace echoa
