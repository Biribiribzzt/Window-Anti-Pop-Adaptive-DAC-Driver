#include "winusb_uac2.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <setupapi.h>
#include <winusb.h>
#include <avrt.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <future>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <sstream>
#include <thread>
#include <vector>

namespace echoa {

namespace {

// {a5dcbf10-6530-11d2-901f-00c04fb951ed}
constexpr GUID kGuidDevInterfaceUsbDevice = {
    0xa5dcbf10, 0x6530, 0x11d2, {0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed}
};

enum class DriverBackend {
    None,
    LibusbK,
    WinUsb
};

using KUSB_HANDLE = PVOID;

struct LibusbKApi {
    HMODULE dll = nullptr;

    using FnUsbK_Initialize = BOOL (WINAPI*)(HANDLE DeviceHandle, KUSB_HANDLE* InterfaceHandle);
    using FnUsbK_Free = BOOL (WINAPI*)(KUSB_HANDLE InterfaceHandle);
    using FnUsbK_GetAssociatedInterface = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        UCHAR AssociatedInterfaceIndex,
        KUSB_HANDLE* AssociatedInterfaceHandle);
    using FnUsbK_QueryInterfaceSettings = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        UCHAR AltSettingIndex,
        PUSB_INTERFACE_DESCRIPTOR UsbAltInterfaceDescriptor);
    using FnUsbK_SetAltInterface = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        UCHAR NumberOrIndex,
        BOOL IsIndex,
        UCHAR AltSettingNumber);
    using FnUsbK_GetDescriptor = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        UCHAR DescriptorType,
        UCHAR Index,
        USHORT LanguageID,
        PUCHAR Buffer,
        UINT BufferLength,
        PUINT LengthTransferred);
    using FnUsbK_ControlTransfer = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        WINUSB_SETUP_PACKET SetupPacket,
        PUCHAR Buffer,
        UINT BufferLength,
        PUINT LengthTransferred,
        LPOVERLAPPED Overlapped);
    using FnUsbK_AbortPipe = BOOL (WINAPI*)(KUSB_HANDLE InterfaceHandle, UCHAR PipeID);
    using FnUsbK_ResetPipe = BOOL (WINAPI*)(KUSB_HANDLE InterfaceHandle, UCHAR PipeID);
    using FnUsbK_SetPipePolicy = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        UCHAR PipeID,
        ULONG PolicyType,
        ULONG ValueLength,
        PVOID Value);
    using FnUsbK_SetPowerPolicy = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        ULONG PolicyType,
        ULONG ValueLength,
        PVOID Value);
    using FnUsbK_IsoWritePipe = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        UCHAR PipeID,
        PUCHAR Buffer,
        UINT BufferLength,
        LPOVERLAPPED Overlapped,
        KISO_CONTEXT* IsoContext);
    using FnUsbK_IsoReadPipe = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        UCHAR PipeID,
        PUCHAR Buffer,
        UINT BufferLength,
        LPOVERLAPPED Overlapped,
        KISO_CONTEXT* IsoContext);
    using FnUsbK_GetOverlappedResult = BOOL (WINAPI*)(
        KUSB_HANDLE InterfaceHandle,
        LPOVERLAPPED Overlapped,
        PUINT lpNumberOfBytesTransferred,
        BOOL bWait);
    using FnIsoK_Init = BOOL (WINAPI*)(KISO_CONTEXT** IsoContext, INT NumberOfPackets, INT StartFrame);
    using FnIsoK_Free = BOOL (WINAPI*)(KISO_CONTEXT* IsoContext);

    FnUsbK_Initialize UsbK_Initialize = nullptr;
    FnUsbK_Free UsbK_Free = nullptr;
    FnUsbK_GetAssociatedInterface UsbK_GetAssociatedInterface = nullptr;
    FnUsbK_QueryInterfaceSettings UsbK_QueryInterfaceSettings = nullptr;
    FnUsbK_SetAltInterface UsbK_SetAltInterface = nullptr;
    FnUsbK_GetDescriptor UsbK_GetDescriptor = nullptr;
    FnUsbK_ControlTransfer UsbK_ControlTransfer = nullptr;
    FnUsbK_AbortPipe UsbK_AbortPipe = nullptr;
    FnUsbK_ResetPipe UsbK_ResetPipe = nullptr;
    FnUsbK_SetPipePolicy UsbK_SetPipePolicy = nullptr;
    FnUsbK_SetPowerPolicy UsbK_SetPowerPolicy = nullptr;
    FnUsbK_IsoWritePipe UsbK_IsoWritePipe = nullptr;
    FnUsbK_IsoReadPipe UsbK_IsoReadPipe = nullptr;
    FnUsbK_GetOverlappedResult UsbK_GetOverlappedResult = nullptr;
    FnIsoK_Init IsoK_Init = nullptr;
    FnIsoK_Free IsoK_Free = nullptr;

    template <typename Fn>
    static bool load_proc(HMODULE mod, const char* name, Fn& out, std::string& missing) {
        FARPROC sym = GetProcAddress(mod, name);
        if (sym == nullptr) {
            out = nullptr;
            missing = name;
            return false;
        }
        std::memcpy(&out, &sym, sizeof(out));
        return true;
    }

    bool load(std::string& err) {
        unload();
        dll = LoadLibraryW(L"libusbK.dll");
        if (dll == nullptr) {
            err = "LoadLibraryW(libusbK.dll) failed (error " + std::to_string(GetLastError()) +
                  "). Bind libusbK in the Anti-Pop DAC Configurator.";
            return false;
        }

        std::string missing;
        const bool ok =
            load_proc(dll, "UsbK_Initialize", UsbK_Initialize, missing) &&
            load_proc(dll, "UsbK_Free", UsbK_Free, missing) &&
            load_proc(dll, "UsbK_GetAssociatedInterface", UsbK_GetAssociatedInterface, missing) &&
            load_proc(dll, "UsbK_QueryInterfaceSettings", UsbK_QueryInterfaceSettings, missing) &&
            load_proc(dll, "UsbK_SetAltInterface", UsbK_SetAltInterface, missing) &&
            load_proc(dll, "UsbK_GetDescriptor", UsbK_GetDescriptor, missing) &&
            load_proc(dll, "UsbK_ControlTransfer", UsbK_ControlTransfer, missing) &&
            load_proc(dll, "UsbK_AbortPipe", UsbK_AbortPipe, missing) &&
            load_proc(dll, "UsbK_ResetPipe", UsbK_ResetPipe, missing) &&
            load_proc(dll, "UsbK_IsoWritePipe", UsbK_IsoWritePipe, missing) &&
            load_proc(dll, "UsbK_IsoReadPipe", UsbK_IsoReadPipe, missing) &&
            load_proc(dll, "UsbK_GetOverlappedResult", UsbK_GetOverlappedResult, missing) &&
            load_proc(dll, "IsoK_Init", IsoK_Init, missing) &&
            load_proc(dll, "IsoK_Free", IsoK_Free, missing);

        if (!ok) {
            err = "libusbK.dll is missing required export: " + missing;
            unload();
            return false;
        }
        // Optional pipe/power policy exports (non-fatal if unavailable)
        (void)load_proc(dll, "UsbK_SetPipePolicy", UsbK_SetPipePolicy, missing);
        (void)load_proc(dll, "UsbK_SetPowerPolicy", UsbK_SetPowerPolicy, missing);
        return true;
    }

    void unload() {
        UsbK_Initialize = nullptr;
        UsbK_Free = nullptr;
        UsbK_GetAssociatedInterface = nullptr;
        UsbK_QueryInterfaceSettings = nullptr;
        UsbK_SetAltInterface = nullptr;
        UsbK_GetDescriptor = nullptr;
        UsbK_ControlTransfer = nullptr;
        UsbK_AbortPipe = nullptr;
        UsbK_ResetPipe = nullptr;
        UsbK_SetPipePolicy = nullptr;
        UsbK_SetPowerPolicy = nullptr;
        UsbK_IsoWritePipe = nullptr;
        UsbK_IsoReadPipe = nullptr;
        UsbK_GetOverlappedResult = nullptr;
        IsoK_Init = nullptr;
        IsoK_Free = nullptr;
        if (dll != nullptr) {
            FreeLibrary(dll);
            dll = nullptr;
        }
    }
};

std::wstring to_upper_w(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towupper(c));
    }
    return s;
}

std::string format_win32_error(DWORD code) {
    LPSTR buf = nullptr;
    DWORD len = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        code,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPSTR>(&buf),
        0,
        nullptr);
    std::string msg;
    if (len > 0 && buf != nullptr) {
        msg.assign(buf, len);
        while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n' || msg.back() == ' ')) {
            msg.pop_back();
        }
    } else {
        msg = "Win32 error " + std::to_string(code);
    }
    if (buf != nullptr) {
        LocalFree(buf);
    }
    return msg;
}

std::string narrow_ascii(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (wchar_t c : w) {
        out.push_back(c <= 0x7F ? static_cast<char>(c) : '?');
    }
    return out;
}

struct DevInfoGuard {
    HDEVINFO h = INVALID_HANDLE_VALUE;
    ~DevInfoGuard() {
        if (h != INVALID_HANDLE_VALUE) {
            SetupDiDestroyDeviceInfoList(h);
        }
    }
    DevInfoGuard() = default;
    explicit DevInfoGuard(HDEVINFO handle) : h(handle) {}
    DevInfoGuard(const DevInfoGuard&) = delete;
    DevInfoGuard& operator=(const DevInfoGuard&) = delete;
};

struct RegKeyGuard {
    HKEY h = nullptr;
    ~RegKeyGuard() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            RegCloseKey(h);
        }
    }
    RegKeyGuard() = default;
    explicit RegKeyGuard(HKEY handle) : h(handle) {}
    RegKeyGuard(const RegKeyGuard&) = delete;
    RegKeyGuard& operator=(const RegKeyGuard&) = delete;
};

struct AvrtGuard {
    HANDLE h = nullptr;
    ~AvrtGuard() {
        if (h != nullptr) {
            AvRevertMmThreadCharacteristics(h);
        }
    }
    AvrtGuard() = default;
    explicit AvrtGuard(HANDLE handle) : h(handle) {}
    AvrtGuard(const AvrtGuard&) = delete;
    AvrtGuard& operator=(const AvrtGuard&) = delete;
};

struct UsbDeviceCandidate {
    std::wstring path;
    DriverBackend backend = DriverBackend::None;
    bool exact_mi = false;
    bool has_mi = false;
};

std::vector<GUID> read_device_interface_guids(HDEVINFO dev_info, SP_DEVINFO_DATA& dev_data) {
    std::vector<GUID> guids;
    HKEY raw_key = SetupDiOpenDevRegKey(dev_info, &dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (raw_key == INVALID_HANDLE_VALUE || raw_key == nullptr) {
        return guids;
    }
    RegKeyGuard key(raw_key);

    auto parse_and_push = [&](const wchar_t* str) {
        if (str == nullptr || *str == L'\0') {
            return;
        }
        GUID g{};
        if (SUCCEEDED(CLSIDFromString(str, &g))) {
            guids.push_back(g);
        }
    };

    DWORD type = 0;
    DWORD size = 0;
    if (RegQueryValueExW(key.h, L"DeviceInterfaceGUIDs", nullptr, &type, nullptr, &size) == ERROR_SUCCESS &&
        size >= sizeof(wchar_t)) {
        std::vector<wchar_t> buf(size / sizeof(wchar_t) + 2, L'\0');
        if (RegQueryValueExW(
                key.h,
                L"DeviceInterfaceGUIDs",
                nullptr,
                &type,
                reinterpret_cast<LPBYTE>(buf.data()),
                &size) == ERROR_SUCCESS) {
            const wchar_t* p = buf.data();
            while (*p != L'\0') {
                parse_and_push(p);
                p += std::wcslen(p) + 1;
            }
        }
    }

    size = 0;
    if (RegQueryValueExW(key.h, L"DeviceInterfaceGUID", nullptr, &type, nullptr, &size) == ERROR_SUCCESS &&
        size >= sizeof(wchar_t)) {
        std::vector<wchar_t> buf(size / sizeof(wchar_t) + 1, L'\0');
        if (RegQueryValueExW(
                key.h,
                L"DeviceInterfaceGUID",
                nullptr,
                &type,
                reinterpret_cast<LPBYTE>(buf.data()),
                &size) == ERROR_SUCCESS) {
            parse_and_push(buf.data());
        }
    }

    return guids;
}

std::wstring format_mi_tag(int16_t mi) {
    std::wostringstream oss;
    oss << L"&MI_" << std::hex << std::uppercase << std::setw(2) << std::setfill(L'0') << (mi & 0xFF);
    return oss.str();
}

void enumerate_interface_paths_for_guid(
    const GUID& guid,
    const std::wstring& vid_pid,
    int16_t target_mi,
    DWORD expected_devinst,
    bool check_devinst,
    DriverBackend backend,
    std::vector<UsbDeviceCandidate>& out_candidates)
{
    DevInfoGuard if_info(SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));
    if (if_info.h == INVALID_HANDLE_VALUE) {
        return;
    }

    const std::wstring expected_mi_tag = (target_mi >= 0) ? (vid_pid + format_mi_tag(target_mi)) : std::wstring{};

    SP_DEVICE_INTERFACE_DATA if_data{};
    if_data.cbSize = sizeof(if_data);
    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(if_info.h, nullptr, &guid, idx, &if_data); ++idx) {
        DWORD req_size = 0;
        SetupDiGetDeviceInterfaceDetailW(if_info.h, &if_data, nullptr, 0, &req_size, nullptr);
        if (req_size == 0) {
            continue;
        }
        std::vector<uint8_t> detail_buf(req_size, 0);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        SP_DEVINFO_DATA dev_data{};
        dev_data.cbSize = sizeof(dev_data);
        if (!SetupDiGetDeviceInterfaceDetailW(if_info.h, &if_data, detail, req_size, nullptr, &dev_data)) {
            continue;
        }

        if (check_devinst && dev_data.DevInst != expected_devinst) {
            continue;
        }

        std::wstring path(detail->DevicePath);
        std::wstring upper = to_upper_w(path);
        if (upper.find(vid_pid) == std::wstring::npos) {
            continue;
        }

        const bool has_mi = upper.find(L"&MI_") != std::wstring::npos;
        const bool is_exact_mi = (target_mi >= 0) && (upper.find(expected_mi_tag) != std::wstring::npos);
        const bool match = (target_mi >= 0) ? is_exact_mi : true;
        if (match) {
            out_candidates.push_back(UsbDeviceCandidate{std::move(path), backend, is_exact_mi, has_mi});
        }
    }
}

std::vector<UsbDeviceCandidate> find_usb_candidate_paths(
    uint16_t vid,
    uint16_t pid,
    int16_t target_mi,
    std::string& non_supported_note)
{
    std::wostringstream vp_ss;
    vp_ss << L"VID_" << std::hex << std::uppercase << std::setw(4) << std::setfill(L'0') << vid
          << L"&PID_" << std::setw(4) << std::setfill(L'0') << pid;
    const std::wstring vid_pid = vp_ss.str();
    const std::wstring expected_mi_tag = (target_mi >= 0) ? (vid_pid + format_mi_tag(target_mi)) : std::wstring{};

    std::vector<UsbDeviceCandidate> raw_candidates;

    DevInfoGuard usb_devs(SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES));
    if (usb_devs.h != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA dev_data{};
        dev_data.cbSize = sizeof(dev_data);
        for (DWORD i = 0; SetupDiEnumDeviceInfo(usb_devs.h, i, &dev_data); ++i) {
            wchar_t id_buf[512]{};
            if (!SetupDiGetDeviceInstanceIdW(usb_devs.h, &dev_data, id_buf, 512, nullptr)) {
                continue;
            }
            const std::wstring inst_upper = to_upper_w(id_buf);
            if (inst_upper.find(vid_pid) == std::wstring::npos) {
                continue;
            }

            const bool has_mi = inst_upper.find(L"&MI_") != std::wstring::npos;
            const bool is_exact_mi = (target_mi >= 0) && (inst_upper.find(expected_mi_tag) != std::wstring::npos);
            if (target_mi >= 0 && !is_exact_mi) {
                continue;
            }

            wchar_t svc_buf[128]{};
            DWORD reg_type = 0;
            std::wstring svc_upper;
            if (SetupDiGetDeviceRegistryPropertyW(
                    usb_devs.h,
                    &dev_data,
                    SPDRP_SERVICE,
                    &reg_type,
                    reinterpret_cast<PBYTE>(svc_buf),
                    sizeof(svc_buf),
                    nullptr)) {
                svc_upper = to_upper_w(svc_buf);
            }

            // Never treat the composite parent driver (USBCCGP) as a direct WinUSB/libusbK target.
            if (svc_upper == L"USBCCGP") {
                if (non_supported_note.empty()) {
                    non_supported_note = "Found " + narrow_ascii(inst_upper) +
                                         " composite parent ('USBCCGP'); waiting for audio MI_xx interface binding.";
                }
                continue;
            }

            DriverBackend backend = DriverBackend::None;
            if (svc_upper == L"LIBUSBK") {
                backend = DriverBackend::LibusbK;
            } else if (svc_upper == L"WINUSB") {
                backend = DriverBackend::WinUsb;
            } else {
                // Only note non-HID audio or exact-target nodes.
                if (svc_upper != L"HIDUSB" && (is_exact_mi || !has_mi || svc_upper == L"USBAUDIO2" || non_supported_note.empty())) {
                    non_supported_note = "Found " + narrow_ascii(inst_upper) +
                                         " bound to service '" +
                                         (svc_upper.empty() ? std::string("none") : narrow_ascii(svc_upper)) +
                                         "' instead of libusbK/WinUSB.";
                }
                continue;
            }

            std::vector<GUID> guids = read_device_interface_guids(usb_devs.h, dev_data);
            guids.push_back(kGuidDevInterfaceUsbDevice);
            for (const GUID& g : guids) {
                enumerate_interface_paths_for_guid(
                    g, vid_pid, target_mi, dev_data.DevInst, true, backend, raw_candidates);
            }
        }
    }

    // Prioritize: LibusbK > WinUsb, exact MI > any MI_xx > non-composite; deduplicate by path.
    auto rank = [](const UsbDeviceCandidate& c) -> int {
        int r = (c.backend == DriverBackend::LibusbK) ? 20 : 0;
        if (c.exact_mi) {
            r += 10;
        } else if (c.has_mi) {
            r += 5;
        }
        return r;
    };
    std::stable_sort(raw_candidates.begin(), raw_candidates.end(), [&](const auto& a, const auto& b) {
        return rank(a) > rank(b);
    });

    std::vector<UsbDeviceCandidate> deduped;
    for (auto& cand : raw_candidates) {
        const std::wstring key = to_upper_w(cand.path);
        bool seen = false;
        for (const auto& ex : deduped) {
            if (to_upper_w(ex.path) == key) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            deduped.push_back(std::move(cand));
        }
    }
    return deduped;
}

uint32_t intervals_per_second_for(uint8_t b_interval, bool is_high_speed) {
    const uint32_t clamped = std::clamp<uint32_t>(b_interval == 0 ? 1u : b_interval, 1u, 16u);
    const uint32_t shift = clamped - 1u;
    if (is_high_speed) {
        const uint32_t uframes = (shift < 16u) ? (1u << shift) : 32768u;
        return std::max<uint32_t>(1u, 8000u / uframes);
    }
    const uint32_t frames = (shift < 16u) ? (1u << shift) : 32768u;
    return std::max<uint32_t>(1u, 1000u / frames);
}

int score_alt_setting(const Uac2AltSetting& alt, uint32_t sample_rate, bool is_high_speed) {
    int score = 0;
    if (alt.channels == 2) {
        score += 10000;
    } else if (alt.channels > 0) {
        score += 1000;
    }

    if (alt.subslot_size > 0 && alt.channels > 0) {
        const uint32_t ips = intervals_per_second_for(alt.b_interval, is_high_speed);
        const uint64_t bytes_per_sec =
            static_cast<uint64_t>(sample_rate) * alt.channels * alt.subslot_size;
        const uint64_t min_pkt_bytes = (bytes_per_sec + ips - 1u) / ips;
        const uint32_t pkt_cap =
            static_cast<uint32_t>(alt.max_packet_size & 0x07FFu) *
            (1u + ((static_cast<uint32_t>(alt.max_packet_size) >> 11u) & 0x03u));
        if (pkt_cap >= min_pkt_bytes) {
            score += 5000;
        }
    }

    if (alt.bit_resolution == 32 && alt.subslot_size == 4) {
        score += 320;
    } else if (alt.bit_resolution == 24 && alt.subslot_size == 4) {
        score += 300;
    } else if (alt.bit_resolution == 24 && alt.subslot_size == 3) {
        score += 280;
    } else if (alt.bit_resolution == 16 && alt.subslot_size == 2) {
        score += 150;
    } else {
        score += static_cast<int>(alt.bit_resolution);
    }

    if (alt.sync_type == Uac2SyncType::Async) {
        score += 20;
    } else if (alt.sync_type == Uac2SyncType::Adaptive) {
        score += 10;
    }
    return score;
}

void pack_float_stereo_to_pcm(
    const float* stereo_in,
    size_t frames,
    uint8_t channels,
    uint8_t subslot_size,
    uint8_t bit_resolution,
    uint8_t* dst)
{
    auto clamp_sample = [](float x) -> double {
        if (!(x >= -1.0f)) {
            return (x < -1.0f) ? -1.0 : 0.0;
        }
        return (x > 1.0f) ? 1.0 : static_cast<double>(x);
    };

    const uint8_t ch_count = std::max<uint8_t>(1u, channels);
    for (size_t f = 0; f < frames; ++f) {
        const float left = stereo_in[f * 2u];
        const float right = stereo_in[f * 2u + 1u];

        for (uint8_t c = 0; c < ch_count; ++c) {
            const float raw = (c == 0) ? left : ((c == 1) ? right : 0.0f);
            const double norm = clamp_sample(raw);

            if (subslot_size == 4 && bit_resolution == 32) {
                double scaled = norm * 2147483647.0;
                if (scaled > 2147483647.0) scaled = 2147483647.0;
                if (scaled < -2147483648.0) scaled = -2147483648.0;
                const uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(std::llround(scaled)));
                dst[0] = static_cast<uint8_t>(u & 0xFFu);
                dst[1] = static_cast<uint8_t>((u >> 8u) & 0xFFu);
                dst[2] = static_cast<uint8_t>((u >> 16u) & 0xFFu);
                dst[3] = static_cast<uint8_t>((u >> 24u) & 0xFFu);
            } else if (subslot_size == 4 && bit_resolution == 24) {
                double scaled = norm * 8388607.0;
                if (scaled > 8388607.0) scaled = 8388607.0;
                if (scaled < -8388608.0) scaled = -8388608.0;
                const uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(std::llround(scaled))) << 8u;
                dst[0] = static_cast<uint8_t>(u & 0xFFu);
                dst[1] = static_cast<uint8_t>((u >> 8u) & 0xFFu);
                dst[2] = static_cast<uint8_t>((u >> 16u) & 0xFFu);
                dst[3] = static_cast<uint8_t>((u >> 24u) & 0xFFu);
            } else if (subslot_size == 3 && bit_resolution == 24) {
                double scaled = norm * 8388607.0;
                if (scaled > 8388607.0) scaled = 8388607.0;
                if (scaled < -8388608.0) scaled = -8388608.0;
                const uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(std::llround(scaled)));
                dst[0] = static_cast<uint8_t>(u & 0xFFu);
                dst[1] = static_cast<uint8_t>((u >> 8u) & 0xFFu);
                dst[2] = static_cast<uint8_t>((u >> 16u) & 0xFFu);
            } else if (subslot_size == 2) {
                double scaled = norm * 32767.0;
                if (scaled > 32767.0) scaled = 32767.0;
                if (scaled < -32768.0) scaled = -32768.0;
                const uint16_t u = static_cast<uint16_t>(static_cast<int16_t>(std::llround(scaled)));
                dst[0] = static_cast<uint8_t>(u & 0xFFu);
                dst[1] = static_cast<uint8_t>((u >> 8u) & 0xFFu);
            } else {
                std::memset(dst, 0, subslot_size);
            }
            dst += subslot_size;
        }
    }
}

double decode_uac2_feedback_hz(const uint8_t* data, uint32_t len, bool is_high_speed) {
    if (is_high_speed && len >= 4) {
        const uint32_t q16_16 =
            static_cast<uint32_t>(data[0]) |
            (static_cast<uint32_t>(data[1]) << 8u) |
            (static_cast<uint32_t>(data[2]) << 16u) |
            (static_cast<uint32_t>(data[3]) << 24u);
        return (static_cast<double>(q16_16) / 65536.0) * 8000.0;
    }
    if (len >= 3) {
        const uint32_t q10_14 =
            static_cast<uint32_t>(data[0]) |
            (static_cast<uint32_t>(data[1]) << 8u) |
            (static_cast<uint32_t>(data[2]) << 16u);
        return (static_cast<double>(q10_14) / 16384.0) * 1000.0;
    }
    return 0.0;
}

bool is_fatal_usb_error(DWORD gle) {
    return gle == ERROR_DEVICE_NOT_CONNECTED ||
           gle == ERROR_BAD_COMMAND ||
           gle == ERROR_GEN_FAILURE ||
           gle == ERROR_NOT_READY ||
           gle == ERROR_INVALID_HANDLE ||
           gle == ERROR_FILE_NOT_FOUND ||
           gle == ERROR_DEV_NOT_EXIST ||
           gle == ERROR_OPERATION_ABORTED;
}

class PageAlignedBuffer {
public:
    PageAlignedBuffer() = default;
    ~PageAlignedBuffer() { release(); }

    PageAlignedBuffer(const PageAlignedBuffer&) = delete;
    PageAlignedBuffer& operator=(const PageAlignedBuffer&) = delete;

    PageAlignedBuffer(PageAlignedBuffer&& other) noexcept
        : ptr_(other.ptr_), size_(other.size_), cap_(other.cap_) {
        other.ptr_ = nullptr;
        other.size_ = 0;
        other.cap_ = 0;
    }

    PageAlignedBuffer& operator=(PageAlignedBuffer&& other) noexcept {
        if (this != &other) {
            release();
            ptr_ = other.ptr_;
            size_ = other.size_;
            cap_ = other.cap_;
            other.ptr_ = nullptr;
            other.size_ = 0;
            other.cap_ = 0;
        }
        return *this;
    }

    uint8_t* data() noexcept { return ptr_; }
    const uint8_t* data() const noexcept { return ptr_; }
    size_t size() const noexcept { return size_; }

    void assign(size_t n, uint8_t fill = 0) {
        if (n == 0) {
            size_ = 0;
            return;
        }
        if (n > cap_) {
            release();
            const size_t aligned_cap = (n + 4095u) & ~size_t{4095u};
            ptr_ = static_cast<uint8_t*>(
                VirtualAlloc(nullptr, aligned_cap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (ptr_ == nullptr) {
                throw std::bad_alloc();
            }
            cap_ = aligned_cap;
        }
        size_ = n;
        std::memset(ptr_, fill, n);
    }

    void resize(size_t n, uint8_t fill = 0) {
        if (n <= cap_) {
            if (n > size_ && ptr_ != nullptr) {
                std::memset(ptr_ + size_, fill, n - size_);
            }
            size_ = n;
            return;
        }
        const size_t aligned_cap = (n + 4095u) & ~size_t{4095u};
        uint8_t* new_ptr = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, aligned_cap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (new_ptr == nullptr) {
            throw std::bad_alloc();
        }
        const size_t copied = std::min(size_, n);
        if (copied > 0 && ptr_ != nullptr) {
            std::memcpy(new_ptr, ptr_, copied);
        }
        if (n > copied) {
            std::memset(new_ptr + copied, fill, n - copied);
        }
        release();
        ptr_ = new_ptr;
        size_ = n;
        cap_ = aligned_cap;
    }

private:
    void release() noexcept {
        if (ptr_ != nullptr) {
            VirtualFree(ptr_, 0, MEM_RELEASE);
            ptr_ = nullptr;
        }
        size_ = 0;
        cap_ = 0;
    }

    uint8_t* ptr_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = 0;
};

} // namespace

IsoBufferLayout compute_iso_buffer_layout(
    uint32_t sample_rate,
    uint32_t buffer_ms,
    uint32_t urb_ms,
    uint8_t channels,
    uint8_t subslot_size,
    uint32_t max_bytes_per_interval,
    uint8_t b_interval,
    bool is_high_speed)
{
    IsoBufferLayout layout{};
    const uint32_t safe_rate = std::max<uint32_t>(1u, sample_rate);
    const uint32_t safe_urb_ms = std::max<uint32_t>(1u, urb_ms);
    const uint32_t safe_buf_ms = std::max<uint32_t>(safe_urb_ms, buffer_ms);
    const uint32_t safe_ch = std::max<uint32_t>(1u, channels);
    const uint32_t safe_subslot = std::max<uint32_t>(1u, subslot_size);

    layout.bytes_per_frame = safe_ch * safe_subslot;
    layout.nominal_frames_per_urb = static_cast<uint32_t>((static_cast<uint64_t>(safe_rate) * safe_urb_ms) / 1000u);
    layout.nominal_bytes_per_urb = layout.nominal_frames_per_urb * layout.bytes_per_frame;

    const uint32_t extra_frames = std::max<uint32_t>(2u, layout.nominal_frames_per_urb / 100u + 2u);
    layout.max_audio_bytes_per_urb = (layout.nominal_frames_per_urb + extra_frames) * layout.bytes_per_frame;

    const uint32_t clamped_interval = std::clamp<uint32_t>(b_interval == 0 ? 1u : b_interval, 1u, 16u);
    const uint32_t shift = clamped_interval - 1u;
    if (is_high_speed) {
        const uint32_t uframes_per_interval = (shift < 16u) ? (1u << shift) : 32768u;
        layout.intervals_per_ms = std::max<uint32_t>(1u, 8u / uframes_per_interval);
    } else {
        layout.intervals_per_ms = 1u;
    }

    const uint32_t safe_max_pkt = std::max<uint32_t>(1u, max_bytes_per_interval);
    layout.frame_quantum_bytes = safe_max_pkt * layout.intervals_per_ms;

    const uint32_t quantum = std::max<uint32_t>(1u, layout.frame_quantum_bytes);
    layout.aligned_buffer_bytes =
        ((layout.max_audio_bytes_per_urb + quantum - 1u) / quantum) * quantum;

    layout.num_urbs = std::max<size_t>(4u, static_cast<size_t>(safe_buf_ms / safe_urb_ms));
    return layout;
}

size_t build_iso_packet_schedule(
    uint32_t sample_rate,
    uint32_t urb_ms,
    uint8_t b_interval,
    bool is_high_speed,
    uint32_t bytes_per_frame,
    double& frame_accum,
    std::vector<uint16_t>& packet_lengths)
{
    const uint32_t safe_rate = std::max<uint32_t>(1u, sample_rate);
    const uint32_t safe_urb_ms = std::max<uint32_t>(1u, urb_ms);
    const uint32_t safe_bpf = std::max<uint32_t>(1u, bytes_per_frame);
    const uint32_t clamped_interval = std::clamp<uint32_t>(b_interval == 0 ? 1u : b_interval, 1u, 16u);
    const uint32_t shift = clamped_interval - 1u;

    double intervals_per_sec = 1000.0;
    size_t num_packets = 1u;
    if (is_high_speed) {
        const uint32_t uframes_per_interval = (shift < 16u) ? (1u << shift) : 32768u;
        intervals_per_sec = 8000.0 / static_cast<double>(uframes_per_interval);
        num_packets = std::max<size_t>(
            1u, static_cast<size_t>((static_cast<uint64_t>(safe_urb_ms) * 8u) / uframes_per_interval));
    } else {
        const uint32_t frames_per_interval = (shift < 16u) ? (1u << shift) : 32768u;
        intervals_per_sec = 1000.0 / static_cast<double>(frames_per_interval);
        num_packets = std::max<size_t>(1u, static_cast<size_t>(safe_urb_ms / frames_per_interval));
    }

    const double frames_per_pkt = static_cast<double>(safe_rate) / intervals_per_sec;
    packet_lengths.resize(num_packets);

    size_t total_frames = 0;
    for (size_t p = 0; p < num_packets; ++p) {
        frame_accum += frames_per_pkt;
        const size_t pkt_frames = static_cast<size_t>(std::max(0.0, std::floor(frame_accum + 1e-9)));
        frame_accum -= static_cast<double>(pkt_frames);
        total_frames += pkt_frames;
        const uint32_t pkt_bytes = static_cast<uint32_t>(pkt_frames) * safe_bpf;
        packet_lengths[p] = static_cast<uint16_t>(std::min<uint32_t>(pkt_bytes, 0xFFFFu));
    }
    return total_frames;
}

struct WinUsbUac2Streamer::Impl {
    // WinUSB slot
    struct UrbSlot {
        std::vector<uint8_t> buf;
        WINUSB_ISOCH_BUFFER_HANDLE reg_handle = nullptr;
        OVERLAPPED ov{};
        bool pending = false;
        ULONG submitted_bytes = 0;
        std::chrono::steady_clock::time_point submit_time{};
    };

    // WinUSB feedback slot
    struct FbSlot {
        static constexpr ULONG kPacketsPerRead = 4;
        std::vector<uint8_t> buf;
        std::vector<USBD_ISO_PACKET_DESCRIPTOR> pkts;
        WINUSB_ISOCH_BUFFER_HANDLE reg_handle = nullptr;
        OVERLAPPED ov{};
        bool pending = false;
        ULONG pkt_stride = 0;
    };

    // libusbK OUT slot
    struct KisoSlot {
        PageAlignedBuffer buf;
        KISO_CONTEXT* iso_ctx = nullptr;
        OVERLAPPED ov{};
        bool pending = false;
        ULONG submitted_bytes = 0;
        std::chrono::steady_clock::time_point submit_time{};
    };

    // libusbK feedback slot
    struct KisoFbSlot {
        static constexpr int kPacketsPerRead = 4;
        std::vector<uint8_t> buf;
        KISO_CONTEXT* iso_ctx = nullptr;
        OVERLAPPED ov{};
        bool pending = false;
        uint16_t pkt_stride = 4;
    };

    DriverBackend backend = DriverBackend::None;
    std::string backend_warning_msg;

    IsoStreamConfig cfg{};
    Uac2Topology topology{};
    Uac2AltSetting chosen_alt{};
    IsoBufferLayout layout{};

    HANDLE dev_handle = INVALID_HANDLE_VALUE;

    // WinUSB handles
    WINUSB_INTERFACE_HANDLE winusb_handle = nullptr;
    WINUSB_INTERFACE_HANDLE as_handle = nullptr;
    WINUSB_PIPE_INFORMATION_EX out_pipe{};
    WINUSB_PIPE_INFORMATION_EX fb_pipe{};

    // libusbK handles
    LibusbKApi libusbk{};
    KUSB_HANDLE kusb_handle = nullptr;
    KUSB_HANDLE kusb_as_handle = nullptr;

    bool as_handle_owned = false;
    bool opened = false;
    bool is_high_speed = true;
    bool has_fb_pipe = false;

    AudioFillCallback callback{};
    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> fatal_error{false};
    HANDLE stop_event = nullptr;
    std::thread worker_thread{};

    std::vector<UrbSlot> urb_slots;
    std::vector<FbSlot> fb_slots;
    std::vector<KisoSlot> kiso_slots;
    std::vector<KisoFbSlot> kiso_fb_slots;

    mutable std::mutex stats_mutex;
    IsoStats stats{};
    std::atomic<double> feedback_hz{0.0};

    bool control_transfer(
        WINUSB_SETUP_PACKET pkt,
        PUCHAR data,
        ULONG length,
        ULONG& transferred)
    {
        if (backend == DriverBackend::LibusbK) {
            UINT xfer = 0;
            BOOL ok = libusbk.UsbK_ControlTransfer(
                kusb_handle, pkt, data, static_cast<UINT>(length), &xfer, nullptr);
            transferred = static_cast<ULONG>(xfer);
            return ok != FALSE;
        }
        return WinUsb_ControlTransfer(winusb_handle, pkt, data, length, &transferred, nullptr) != FALSE;
    }

    bool send_clock_rate(uint32_t rate, std::string& err) {
        if (topology.clock_source_id == 0) {
            return true;
        }
        uint8_t data[4] = {
            static_cast<uint8_t>(rate & 0xFFu),
            static_cast<uint8_t>((rate >> 8u) & 0xFFu),
            static_cast<uint8_t>((rate >> 16u) & 0xFFu),
            static_cast<uint8_t>((rate >> 24u) & 0xFFu)
        };
        WINUSB_SETUP_PACKET pkt{};
        pkt.RequestType = 0x21; // Host-to-Device, Class, Interface
        pkt.Request = 0x01;     // UAC2 CUR
        pkt.Value = 0x0100;     // CS_SAM_FREQ_CONTROL
        pkt.Index = static_cast<USHORT>(
            (static_cast<uint16_t>(topology.clock_source_id) << 8u) | topology.ac_interface_num);
        pkt.Length = 4;

        ULONG transferred = 0;
        if (!control_transfer(pkt, data, 4, transferred)) {
            err = "Clock Source SET_CUR (" + std::to_string(rate) + " Hz) failed: " +
                  format_win32_error(GetLastError());
            return false;
        }
        return true;
    }

    void configure_feature_unit(float volume_db) {
        if (topology.feature_unit_id == 0) {
            return;
        }
        const float clamped_db = std::clamp(volume_db, -127.0f, 0.0f);
        const int16_t vol_q8 = static_cast<int16_t>(std::lround(clamped_db * 256.0f));
        const uint16_t fu_index = static_cast<uint16_t>(
            (static_cast<uint16_t>(topology.feature_unit_id) << 8u) | topology.ac_interface_num);

        for (uint8_t ch = 0; ch <= 2; ++ch) {
            uint8_t mute_val = 0;
            WINUSB_SETUP_PACKET mute_pkt{};
            mute_pkt.RequestType = 0x21;
            mute_pkt.Request = 0x01;
            mute_pkt.Value = static_cast<USHORT>((0x01u << 8u) | ch);
            mute_pkt.Index = fu_index;
            mute_pkt.Length = 1;
            ULONG xfer = 0;
            control_transfer(mute_pkt, &mute_val, 1, xfer);

            uint8_t vol_bytes[2] = {
                static_cast<uint8_t>(static_cast<uint16_t>(vol_q8) & 0xFFu),
                static_cast<uint8_t>((static_cast<uint16_t>(vol_q8) >> 8u) & 0xFFu)
            };
            WINUSB_SETUP_PACKET vol_pkt{};
            vol_pkt.RequestType = 0x21;
            vol_pkt.Request = 0x01;
            vol_pkt.Value = static_cast<USHORT>((0x02u << 8u) | ch);
            vol_pkt.Index = fu_index;
            vol_pkt.Length = 2;
            control_transfer(vol_pkt, vol_bytes, 2, xfer);
        }
    }

    bool resolve_as_interface_winusb(uint8_t target_iface, std::string& err) {
        USB_INTERFACE_DESCRIPTOR if_desc{};
        if (WinUsb_QueryInterfaceSettings(winusb_handle, 0, &if_desc) &&
            if_desc.bInterfaceNumber == target_iface) {
            as_handle = winusb_handle;
            as_handle_owned = false;
            return true;
        }

        for (UCHAR assoc_idx = 0;; ++assoc_idx) {
            WINUSB_INTERFACE_HANDLE assoc = nullptr;
            if (!WinUsb_GetAssociatedInterface(winusb_handle, assoc_idx, &assoc)) {
                const DWORD gle = GetLastError();
                if (gle == ERROR_NO_MORE_ITEMS) {
                    break;
                }
                err = "WinUsb_GetAssociatedInterface(" + std::to_string(assoc_idx) +
                      ") failed: " + format_win32_error(gle);
                return false;
            }
            USB_INTERFACE_DESCRIPTOR assoc_desc{};
            if (WinUsb_QueryInterfaceSettings(assoc, 0, &assoc_desc) &&
                assoc_desc.bInterfaceNumber == target_iface) {
                as_handle = assoc;
                as_handle_owned = true;
                return true;
            }
            WinUsb_Free(assoc);
        }

        err = "Could not locate WinUSB associated interface for AudioStreaming interface " +
              std::to_string(target_iface) + ".";
        return false;
    }

    bool resolve_as_interface_libusbk(uint8_t target_iface, std::string& err) {
        USB_INTERFACE_DESCRIPTOR if_desc{};
        if (libusbk.UsbK_QueryInterfaceSettings(kusb_handle, 0, &if_desc) &&
            if_desc.bInterfaceNumber == target_iface) {
            kusb_as_handle = kusb_handle;
            as_handle_owned = false;
            return true;
        }

        for (UCHAR assoc_idx = 0;; ++assoc_idx) {
            KUSB_HANDLE assoc = nullptr;
            if (!libusbk.UsbK_GetAssociatedInterface(kusb_handle, assoc_idx, &assoc)) {
                const DWORD gle = GetLastError();
                if (gle == ERROR_NO_MORE_ITEMS) {
                    break;
                }
                err = "UsbK_GetAssociatedInterface(" + std::to_string(assoc_idx) +
                      ") failed: " + format_win32_error(gle);
                return false;
            }
            USB_INTERFACE_DESCRIPTOR assoc_desc{};
            if (libusbk.UsbK_QueryInterfaceSettings(assoc, 0, &assoc_desc) &&
                assoc_desc.bInterfaceNumber == target_iface) {
                kusb_as_handle = assoc;
                as_handle_owned = true;
                return true;
            }
            libusbk.UsbK_Free(assoc);
        }

        err = "Could not locate libusbK associated interface for AudioStreaming interface " +
              std::to_string(target_iface) + ".";
        return false;
    }

    void cleanup_iso_resources() {
        for (auto& slot : urb_slots) {
            if (slot.reg_handle != nullptr) {
                WinUsb_UnregisterIsochBuffer(slot.reg_handle);
                slot.reg_handle = nullptr;
            }
            if (slot.ov.hEvent != nullptr) {
                CloseHandle(slot.ov.hEvent);
                slot.ov.hEvent = nullptr;
            }
            slot.pending = false;
        }
        urb_slots.clear();

        for (auto& fb : fb_slots) {
            if (fb.reg_handle != nullptr) {
                WinUsb_UnregisterIsochBuffer(fb.reg_handle);
                fb.reg_handle = nullptr;
            }
            if (fb.ov.hEvent != nullptr) {
                CloseHandle(fb.ov.hEvent);
                fb.ov.hEvent = nullptr;
            }
            fb.pending = false;
        }
        fb_slots.clear();

        for (auto& slot : kiso_slots) {
            if (slot.iso_ctx != nullptr && libusbk.IsoK_Free != nullptr) {
                libusbk.IsoK_Free(slot.iso_ctx);
                slot.iso_ctx = nullptr;
            }
            if (slot.ov.hEvent != nullptr) {
                CloseHandle(slot.ov.hEvent);
                slot.ov.hEvent = nullptr;
            }
            slot.pending = false;
        }
        kiso_slots.clear();

        for (auto& fb : kiso_fb_slots) {
            if (fb.iso_ctx != nullptr && libusbk.IsoK_Free != nullptr) {
                libusbk.IsoK_Free(fb.iso_ctx);
                fb.iso_ctx = nullptr;
            }
            if (fb.ov.hEvent != nullptr) {
                CloseHandle(fb.ov.hEvent);
                fb.ov.hEvent = nullptr;
            }
            fb.pending = false;
        }
        kiso_fb_slots.clear();

        if (stop_event != nullptr) {
            CloseHandle(stop_event);
            stop_event = nullptr;
        }
    }

    // ---- WinUSB streaming helpers ----
    bool submit_winusb_out(
        UrbSlot& slot,
        bool continue_stream,
        std::vector<float>& float_scratch,
        double& frame_accum)
    {
        frame_accum += (static_cast<double>(cfg.sample_rate) * static_cast<double>(cfg.urb_ms)) / 1000.0;
        size_t frames_this_urb = static_cast<size_t>(std::floor(frame_accum + 1e-9));
        frame_accum -= static_cast<double>(frames_this_urb);

        const size_t max_frames_in_buf =
            (layout.bytes_per_frame > 0) ? (slot.buf.size() / layout.bytes_per_frame) : 0;
        if (frames_this_urb > max_frames_in_buf) {
            frames_this_urb = max_frames_in_buf;
        }
        if (frames_this_urb == 0) {
            frames_this_urb = 1;
        }

        if (float_scratch.size() < frames_this_urb * 2u) {
            float_scratch.resize(frames_this_urb * 2u, 0.0f);
        }

        const double cur_fb = feedback_hz.load(std::memory_order_acquire);
        const double fb_ratio = (cur_fb > 0.0) ? (cur_fb / static_cast<double>(cfg.sample_rate)) : 1.0;

        std::fill(float_scratch.begin(), float_scratch.begin() + frames_this_urb * 2u, 0.0f);
        callback(float_scratch.data(), frames_this_urb, fb_ratio);

        pack_float_stereo_to_pcm(
            float_scratch.data(),
            frames_this_urb,
            chosen_alt.channels,
            chosen_alt.subslot_size,
            chosen_alt.bit_resolution,
            slot.buf.data());

        const ULONG xfer_bytes = static_cast<ULONG>(frames_this_urb * layout.bytes_per_frame);
        HANDLE ev = slot.ov.hEvent;
        std::memset(&slot.ov, 0, sizeof(slot.ov));
        slot.ov.hEvent = ev;
        ResetEvent(ev);

        slot.submitted_bytes = xfer_bytes;
        slot.submit_time = std::chrono::steady_clock::now();

        BOOL ok = WinUsb_WriteIsochPipeAsap(
            slot.reg_handle,
            0,
            xfer_bytes,
            continue_stream ? TRUE : FALSE,
            &slot.ov);

        DWORD gle = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && gle != ERROR_IO_PENDING && continue_stream) {
            {
                std::lock_guard<std::mutex> lk(stats_mutex);
                stats.iso_errors++;
            }
            std::memset(&slot.ov, 0, sizeof(slot.ov));
            slot.ov.hEvent = ev;
            ResetEvent(ev);
            ok = WinUsb_WriteIsochPipeAsap(slot.reg_handle, 0, xfer_bytes, FALSE, &slot.ov);
            gle = ok ? ERROR_SUCCESS : GetLastError();
        }

        if (ok || gle == ERROR_IO_PENDING) {
            slot.pending = true;
            std::lock_guard<std::mutex> lk(stats_mutex);
            stats.urbs_submitted++;
            return true;
        }

        slot.pending = false;
        std::lock_guard<std::mutex> lk(stats_mutex);
        stats.iso_errors++;
        stats.last_win32_err = gle;
        return false;
    }

    bool submit_winusb_fb(FbSlot& fb, bool continue_stream) {
        if (!has_fb_pipe || fb.reg_handle == nullptr) {
            return false;
        }
        HANDLE ev = fb.ov.hEvent;
        std::memset(&fb.ov, 0, sizeof(fb.ov));
        fb.ov.hEvent = ev;
        ResetEvent(ev);
        std::memset(fb.pkts.data(), 0, fb.pkts.size() * sizeof(USBD_ISO_PACKET_DESCRIPTOR));

        const ULONG total_bytes = static_cast<ULONG>(fb.buf.size());
        BOOL ok = WinUsb_ReadIsochPipeAsap(
            fb.reg_handle,
            0,
            total_bytes,
            continue_stream ? TRUE : FALSE,
            FbSlot::kPacketsPerRead,
            fb.pkts.data(),
            &fb.ov);

        DWORD gle = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && gle != ERROR_IO_PENDING && continue_stream) {
            std::memset(&fb.ov, 0, sizeof(fb.ov));
            fb.ov.hEvent = ev;
            ResetEvent(ev);
            std::memset(fb.pkts.data(), 0, fb.pkts.size() * sizeof(USBD_ISO_PACKET_DESCRIPTOR));
            ok = WinUsb_ReadIsochPipeAsap(
                fb.reg_handle,
                0,
                total_bytes,
                FALSE,
                FbSlot::kPacketsPerRead,
                fb.pkts.data(),
                &fb.ov);
            gle = ok ? ERROR_SUCCESS : GetLastError();
        }

        fb.pending = (ok || gle == ERROR_IO_PENDING);
        return fb.pending;
    }

    void process_winusb_fb_completion(FbSlot& fb) {
        DWORD xfer = 0;
        const BOOL ok = WinUsb_GetOverlappedResult(as_handle, &fb.ov, &xfer, FALSE);
        fb.pending = false;
        if (ok) {
            for (ULONG i = 0; i < FbSlot::kPacketsPerRead; ++i) {
                const auto& p = fb.pkts[i];
                if (USBD_SUCCESS(p.Status) && p.Length >= 3 &&
                    static_cast<size_t>(p.Offset) + p.Length <= fb.buf.size()) {
                    const double hz = decode_uac2_feedback_hz(fb.buf.data() + p.Offset, p.Length, is_high_speed);
                    const double min_hz = static_cast<double>(cfg.sample_rate) * 0.95;
                    const double max_hz = static_cast<double>(cfg.sample_rate) * 1.05;
                    if (hz >= min_hz && hz <= max_hz) {
                        feedback_hz.store(hz, std::memory_order_release);
                        std::lock_guard<std::mutex> lk(stats_mutex);
                        stats.feedback_hz = hz;
                    }
                }
            }
        }
        if (!stop_requested.load(std::memory_order_acquire)) {
            submit_winusb_fb(fb, true);
        }
    }

    void stream_loop_winusb(std::promise<std::string>& ready_promise) {
        std::vector<float> float_scratch(
            std::max<size_t>(64u, layout.nominal_frames_per_urb * 2u + 32u), 0.0f);
        double frame_accum = 0.0;

        for (size_t i = 0; i < urb_slots.size(); ++i) {
            if (!submit_winusb_out(urb_slots[i], i > 0, float_scratch, frame_accum)) {
                ready_promise.set_value(
                    "Failed to pre-queue WinUSB isochronous OUT URB " + std::to_string(i) + ": " +
                    format_win32_error(GetLastError()));
                WinUsb_AbortPipe(as_handle, out_pipe.PipeId);
                for (auto& s : urb_slots) {
                    if (s.pending) {
                        DWORD dummy = 0;
                        WinUsb_GetOverlappedResult(as_handle, &s.ov, &dummy, TRUE);
                        s.pending = false;
                    }
                }
                return;
            }
        }

        if (has_fb_pipe) {
            for (size_t i = 0; i < fb_slots.size(); ++i) {
                submit_winusb_fb(fb_slots[i], i > 0);
            }
        }

        ready_promise.set_value("");

        size_t head_idx = 0;
        bool need_resync = false;
        size_t consecutive_errors = 0;
        constexpr size_t kMaxConsecutiveErrors = 8;

        while (!stop_requested.load(std::memory_order_acquire)) {
            std::vector<HANDLE> wait_handles;
            wait_handles.reserve(2 + fb_slots.size());
            wait_handles.push_back(stop_event);
            if (urb_slots[head_idx].pending) {
                wait_handles.push_back(urb_slots[head_idx].ov.hEvent);
            }
            for (const auto& fb : fb_slots) {
                if (fb.pending) {
                    wait_handles.push_back(fb.ov.hEvent);
                }
            }

            const DWORD wait_res = WaitForMultipleObjects(
                static_cast<DWORD>(wait_handles.size()),
                wait_handles.data(),
                FALSE,
                50);

            if (stop_requested.load(std::memory_order_acquire) || wait_res == WAIT_OBJECT_0) {
                break;
            }
            if (wait_res == WAIT_FAILED) {
                fatal_error.store(true, std::memory_order_release);
                break;
            }

            for (auto& fb : fb_slots) {
                if (fb.pending && WaitForSingleObject(fb.ov.hEvent, 0) == WAIT_OBJECT_0) {
                    process_winusb_fb_completion(fb);
                }
            }

            bool abort_fatal = false;
            for (size_t drained = 0; drained < urb_slots.size(); ++drained) {
                if (stop_requested.load(std::memory_order_acquire)) {
                    break;
                }
                UrbSlot& slot = urb_slots[head_idx];
                if (!slot.pending) {
                    if (!submit_winusb_out(slot, !need_resync, float_scratch, frame_accum)) {
                        const DWORD gle = GetLastError();
                        if (is_fatal_usb_error(gle) || ++consecutive_errors >= kMaxConsecutiveErrors) {
                            abort_fatal = true;
                            break;
                        }
                        need_resync = true;
                        break;
                    }
                    need_resync = false;
                    head_idx = (head_idx + 1u) % urb_slots.size();
                    continue;
                }

                if (WaitForSingleObject(slot.ov.hEvent, 0) != WAIT_OBJECT_0) {
                    break;
                }

                DWORD xfer = 0;
                const BOOL ok = WinUsb_GetOverlappedResult(as_handle, &slot.ov, &xfer, FALSE);
                const DWORD gle = ok ? ERROR_SUCCESS : GetLastError();
                const auto now = std::chrono::steady_clock::now();
                const double elapsed_ms =
                    std::chrono::duration<double, std::milli>(now - slot.submit_time).count();
                slot.pending = false;

                {
                    std::lock_guard<std::mutex> lk(stats_mutex);
                    stats.urbs_completed++;
                    if (elapsed_ms > stats.max_completion_ms) {
                        stats.max_completion_ms = elapsed_ms;
                    }
                    if (!ok) {
                        stats.iso_errors++;
                        need_resync = true;
                    } else if (xfer == 0 && slot.submitted_bytes > 0) {
                        stats.underruns++;
                    }
                }

                if (!ok) {
                    if ((!stop_requested.load(std::memory_order_acquire) && is_fatal_usb_error(gle)) ||
                        ++consecutive_errors >= kMaxConsecutiveErrors) {
                        abort_fatal = true;
                        break;
                    }
                } else {
                    consecutive_errors = 0;
                }

                if (!submit_winusb_out(slot, !need_resync, float_scratch, frame_accum)) {
                    const DWORD sub_gle = GetLastError();
                    if (is_fatal_usb_error(sub_gle) || ++consecutive_errors >= kMaxConsecutiveErrors) {
                        abort_fatal = true;
                        break;
                    }
                    need_resync = true;
                } else {
                    need_resync = false;
                }
                head_idx = (head_idx + 1u) % urb_slots.size();
            }

            if (abort_fatal) {
                fatal_error.store(true, std::memory_order_release);
                break;
            }
        }

        WinUsb_AbortPipe(as_handle, out_pipe.PipeId);
        if (has_fb_pipe) {
            WinUsb_AbortPipe(as_handle, fb_pipe.PipeId);
        }

        for (auto& slot : urb_slots) {
            if (slot.pending) {
                DWORD dummy = 0;
                WinUsb_GetOverlappedResult(as_handle, &slot.ov, &dummy, TRUE);
                slot.pending = false;
            }
        }
        for (auto& fb : fb_slots) {
            if (fb.pending) {
                DWORD dummy = 0;
                WinUsb_GetOverlappedResult(as_handle, &fb.ov, &dummy, TRUE);
                fb.pending = false;
            }
        }
    }

    // ---- libusbK streaming helpers ----
    bool submit_kiso_out(
        KisoSlot& slot,
        std::vector<float>& float_scratch,
        std::vector<uint16_t>& packet_lengths,
        double& frame_accum)
    {
        size_t total_frames = build_iso_packet_schedule(
            cfg.sample_rate,
            cfg.urb_ms,
            chosen_alt.b_interval,
            is_high_speed,
            layout.bytes_per_frame,
            frame_accum,
            packet_lengths);

        const size_t total_bytes = std::accumulate(packet_lengths.begin(), packet_lengths.end(), size_t{0});
        if (total_bytes > slot.buf.size()) {
            slot.buf.resize(total_bytes, 0);
        }

        if (float_scratch.size() < total_frames * 2u) {
            float_scratch.resize(total_frames * 2u, 0.0f);
        }

        const double cur_fb = feedback_hz.load(std::memory_order_acquire);
        const double fb_ratio = (cur_fb > 0.0) ? (cur_fb / static_cast<double>(cfg.sample_rate)) : 1.0;

        std::fill(float_scratch.begin(), float_scratch.begin() + total_frames * 2u, 0.0f);
        callback(float_scratch.data(), total_frames, fb_ratio);

        pack_float_stereo_to_pcm(
            float_scratch.data(),
            total_frames,
            chosen_alt.channels,
            chosen_alt.subslot_size,
            chosen_alt.bit_resolution,
            slot.buf.data());

        slot.iso_ctx->Flags = 0;
        slot.iso_ctx->StartFrame = 0;
        slot.iso_ctx->ErrorCount = 0;
        slot.iso_ctx->UrbHdrStatus = 0;
        slot.iso_ctx->NumberOfPackets = static_cast<int16_t>(packet_lengths.size());

        uint32_t offset = 0;
        for (size_t p = 0; p < packet_lengths.size(); ++p) {
            slot.iso_ctx->IsoPackets[p].Offset = offset;
            slot.iso_ctx->IsoPackets[p].Length = packet_lengths[p];
            slot.iso_ctx->IsoPackets[p].Status = 0;
            offset += packet_lengths[p];
        }

        HANDLE ev = slot.ov.hEvent;
        std::memset(&slot.ov, 0, sizeof(slot.ov));
        slot.ov.hEvent = ev;
        ResetEvent(ev);

        slot.submitted_bytes = static_cast<ULONG>(total_bytes);
        slot.submit_time = std::chrono::steady_clock::now();

        const BOOL ok = libusbk.UsbK_IsoWritePipe(
            kusb_as_handle,
            chosen_alt.ep_out_addr,
            slot.buf.data(),
            static_cast<UINT>(total_bytes),
            &slot.ov,
            slot.iso_ctx);

        const DWORD gle = ok ? ERROR_SUCCESS : GetLastError();
        if (ok || gle == ERROR_IO_PENDING) {
            slot.pending = true;
            std::lock_guard<std::mutex> lk(stats_mutex);
            stats.urbs_submitted++;
            return true;
        }

        slot.pending = false;
        std::lock_guard<std::mutex> lk(stats_mutex);
        stats.iso_errors++;
        stats.last_win32_err = gle;
        return false;
    }

    bool submit_kiso_fb(KisoFbSlot& fb) {
        if (!has_fb_pipe || fb.iso_ctx == nullptr) {
            return false;
        }
        fb.iso_ctx->Flags = 0;
        fb.iso_ctx->StartFrame = 0;
        fb.iso_ctx->ErrorCount = 0;
        fb.iso_ctx->UrbHdrStatus = 0;
        fb.iso_ctx->NumberOfPackets = KisoFbSlot::kPacketsPerRead;

        uint32_t offset = 0;
        for (int p = 0; p < KisoFbSlot::kPacketsPerRead; ++p) {
            fb.iso_ctx->IsoPackets[p].Offset = offset;
            fb.iso_ctx->IsoPackets[p].Length = fb.pkt_stride;
            fb.iso_ctx->IsoPackets[p].Status = 0;
            offset += fb.pkt_stride;
        }

        HANDLE ev = fb.ov.hEvent;
        std::memset(&fb.ov, 0, sizeof(fb.ov));
        fb.ov.hEvent = ev;
        ResetEvent(ev);

        const BOOL ok = libusbk.UsbK_IsoReadPipe(
            kusb_as_handle,
            chosen_alt.ep_fb_addr,
            fb.buf.data(),
            static_cast<UINT>(fb.buf.size()),
            &fb.ov,
            fb.iso_ctx);

        const DWORD gle = ok ? ERROR_SUCCESS : GetLastError();
        fb.pending = (ok || gle == ERROR_IO_PENDING);
        return fb.pending;
    }

    void process_kiso_fb_completion(KisoFbSlot& fb) {
        UINT xfer = 0;
        const BOOL ok = libusbk.UsbK_GetOverlappedResult(kusb_as_handle, &fb.ov, &xfer, FALSE);
        fb.pending = false;
        if (ok) {
            const int pkt_count = std::min<int>(fb.iso_ctx->NumberOfPackets, KisoFbSlot::kPacketsPerRead);
            for (int i = 0; i < pkt_count; ++i) {
                const auto& p = fb.iso_ctx->IsoPackets[i];
                if (p.Status == 0 && p.Length >= 3 &&
                    static_cast<size_t>(p.Offset) + p.Length <= fb.buf.size()) {
                    const double hz = decode_uac2_feedback_hz(fb.buf.data() + p.Offset, p.Length, is_high_speed);
                    const double min_hz = static_cast<double>(cfg.sample_rate) * 0.95;
                    const double max_hz = static_cast<double>(cfg.sample_rate) * 1.05;
                    if (hz >= min_hz && hz <= max_hz) {
                        feedback_hz.store(hz, std::memory_order_release);
                        std::lock_guard<std::mutex> lk(stats_mutex);
                        stats.feedback_hz = hz;
                    }
                }
            }
        }
        if (!stop_requested.load(std::memory_order_acquire)) {
            submit_kiso_fb(fb);
        }
    }

    void stream_loop_libusbk(std::promise<std::string>& ready_promise) {
        std::vector<float> float_scratch(
            std::max<size_t>(64u, layout.nominal_frames_per_urb * 2u + 32u), 0.0f);
        std::vector<uint16_t> packet_lengths;
        double frame_accum = 0.0;

        for (size_t i = 0; i < kiso_slots.size(); ++i) {
            if (!submit_kiso_out(kiso_slots[i], float_scratch, packet_lengths, frame_accum)) {
                ready_promise.set_value(
                    "Failed to pre-queue libusbK isochronous OUT URB " + std::to_string(i) + ": " +
                    format_win32_error(GetLastError()));
                libusbk.UsbK_AbortPipe(kusb_as_handle, chosen_alt.ep_out_addr);
                for (auto& s : kiso_slots) {
                    if (s.pending) {
                        UINT dummy = 0;
                        libusbk.UsbK_GetOverlappedResult(kusb_as_handle, &s.ov, &dummy, TRUE);
                        s.pending = false;
                    }
                }
                return;
            }
        }

        if (has_fb_pipe) {
            for (auto& fb : kiso_fb_slots) {
                submit_kiso_fb(fb);
            }
        }

        ready_promise.set_value("");

        size_t head_idx = 0;
        size_t consecutive_errors = 0;
        size_t consecutive_partial_err_urbs = 0;
        auto last_pipe_resync_tp = std::chrono::steady_clock::time_point::min();
        constexpr size_t kMaxConsecutiveErrors = 8;

        while (!stop_requested.load(std::memory_order_acquire)) {
            std::vector<HANDLE> wait_handles;
            wait_handles.reserve(2 + kiso_fb_slots.size());
            wait_handles.push_back(stop_event);
            if (kiso_slots[head_idx].pending) {
                wait_handles.push_back(kiso_slots[head_idx].ov.hEvent);
            }
            for (const auto& fb : kiso_fb_slots) {
                if (fb.pending) {
                    wait_handles.push_back(fb.ov.hEvent);
                }
            }

            const DWORD wait_res = WaitForMultipleObjects(
                static_cast<DWORD>(wait_handles.size()),
                wait_handles.data(),
                FALSE,
                50);

            if (stop_requested.load(std::memory_order_acquire) || wait_res == WAIT_OBJECT_0) {
                break;
            }
            if (wait_res == WAIT_FAILED) {
                fatal_error.store(true, std::memory_order_release);
                break;
            }

            for (auto& fb : kiso_fb_slots) {
                if (fb.pending && WaitForSingleObject(fb.ov.hEvent, 0) == WAIT_OBJECT_0) {
                    process_kiso_fb_completion(fb);
                }
            }

            bool abort_fatal = false;
            for (size_t drained = 0; drained < kiso_slots.size(); ++drained) {
                if (stop_requested.load(std::memory_order_acquire)) {
                    break;
                }
                KisoSlot& slot = kiso_slots[head_idx];
                if (!slot.pending) {
                    if (!submit_kiso_out(slot, float_scratch, packet_lengths, frame_accum)) {
                        const DWORD gle = GetLastError();
                        if (is_fatal_usb_error(gle) || ++consecutive_errors >= kMaxConsecutiveErrors) {
                            abort_fatal = true;
                            break;
                        }
                        break;
                    }
                    head_idx = (head_idx + 1u) % kiso_slots.size();
                    continue;
                }

                if (WaitForSingleObject(slot.ov.hEvent, 0) != WAIT_OBJECT_0) {
                    break;
                }

                UINT xfer = 0;
                const BOOL ok = libusbk.UsbK_GetOverlappedResult(kusb_as_handle, &slot.ov, &xfer, FALSE);
                const DWORD gle = ok ? ERROR_SUCCESS : GetLastError();
                const auto now = std::chrono::steady_clock::now();
                const double elapsed_ms =
                    std::chrono::duration<double, std::milli>(now - slot.submit_time).count();
                slot.pending = false;

                const bool all_pkts_failed =
                    ok && slot.iso_ctx->NumberOfPackets > 0 &&
                    slot.iso_ctx->ErrorCount >= slot.iso_ctx->NumberOfPackets;

                {
                    std::lock_guard<std::mutex> lk(stats_mutex);
                    stats.urbs_completed++;
                    if (elapsed_ms > stats.max_completion_ms) {
                        stats.max_completion_ms = elapsed_ms;
                    }
                    if (!ok) {
                        stats.iso_errors++;
                        stats.last_win32_err = gle;
                    } else if (slot.iso_ctx->ErrorCount > 0) {
                        stats.iso_errors += static_cast<uint64_t>(slot.iso_ctx->ErrorCount);
                    }
                    if (!ok || slot.iso_ctx->ErrorCount > 0) {
                        stats.last_urb_status = slot.iso_ctx->UrbHdrStatus;
                        const int pkt_n = std::max<int>(0, slot.iso_ctx->NumberOfPackets);
                        for (int p_idx = 0; p_idx < pkt_n; ++p_idx) {
                            if (slot.iso_ctx->IsoPackets[p_idx].Status != 0) {
                                stats.last_pkt_status = slot.iso_ctx->IsoPackets[p_idx].Status;
                                break;
                            }
                        }
                    }
                    if (ok && xfer == 0 && slot.submitted_bytes > 0) {
                        stats.underruns++;
                    }
                }

                if (!ok || all_pkts_failed) {
                    consecutive_partial_err_urbs = 0;
                    if ((!stop_requested.load(std::memory_order_acquire) && !ok && is_fatal_usb_error(gle)) ||
                        ++consecutive_errors >= kMaxConsecutiveErrors) {
                        abort_fatal = true;
                        break;
                    }
                } else {
                    consecutive_errors = 0;
                    if (slot.iso_ctx->ErrorCount > 0) {
                        ++consecutive_partial_err_urbs;
                    } else {
                        consecutive_partial_err_urbs = 0;
                    }
                }

                if (consecutive_partial_err_urbs >= 8 &&
                    (last_pipe_resync_tp == std::chrono::steady_clock::time_point::min() ||
                     now - last_pipe_resync_tp >= std::chrono::seconds(10))) {
                    libusbk.UsbK_AbortPipe(kusb_as_handle, chosen_alt.ep_out_addr);
                    for (auto& s : kiso_slots) {
                        if (s.pending) {
                            UINT dummy = 0;
                            libusbk.UsbK_GetOverlappedResult(kusb_as_handle, &s.ov, &dummy, TRUE);
                            s.pending = false;
                        }
                    }
                    libusbk.UsbK_ResetPipe(kusb_as_handle, chosen_alt.ep_out_addr);
                    for (size_t i = 0; i < kiso_slots.size(); ++i) {
                        if (!submit_kiso_out(kiso_slots[i], float_scratch, packet_lengths, frame_accum)) {
                            const DWORD resync_gle = GetLastError();
                            if (is_fatal_usb_error(resync_gle) || ++consecutive_errors >= kMaxConsecutiveErrors) {
                                abort_fatal = true;
                                break;
                            }
                        }
                    }
                    head_idx = 0;
                    consecutive_partial_err_urbs = 0;
                    last_pipe_resync_tp = now;
                    {
                        std::lock_guard<std::mutex> lk(stats_mutex);
                        stats.pipe_resyncs++;
                    }
                    break;
                }

                if (!submit_kiso_out(slot, float_scratch, packet_lengths, frame_accum)) {
                    const DWORD sub_gle = GetLastError();
                    if (is_fatal_usb_error(sub_gle) || ++consecutive_errors >= kMaxConsecutiveErrors) {
                        abort_fatal = true;
                        break;
                    }
                }
                head_idx = (head_idx + 1u) % kiso_slots.size();
            }

            if (abort_fatal) {
                fatal_error.store(true, std::memory_order_release);
                break;
            }
        }

        libusbk.UsbK_AbortPipe(kusb_as_handle, chosen_alt.ep_out_addr);
        if (has_fb_pipe) {
            libusbk.UsbK_AbortPipe(kusb_as_handle, chosen_alt.ep_fb_addr);
        }

        for (auto& slot : kiso_slots) {
            if (slot.pending) {
                UINT dummy = 0;
                libusbk.UsbK_GetOverlappedResult(kusb_as_handle, &slot.ov, &dummy, TRUE);
                slot.pending = false;
            }
        }
        for (auto& fb : kiso_fb_slots) {
            if (fb.pending) {
                UINT dummy = 0;
                libusbk.UsbK_GetOverlappedResult(kusb_as_handle, &fb.ov, &dummy, TRUE);
                fb.pending = false;
            }
        }
    }

    void stream_loop(std::promise<std::string>& ready_promise) {
        DWORD task_index = 0;
        AvrtGuard avrt(AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index));
        if (avrt.h != nullptr) {
            AvSetMmThreadPriority(avrt.h, AVRT_PRIORITY_CRITICAL);
        }
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

        if (backend == DriverBackend::LibusbK) {
            stream_loop_libusbk(ready_promise);
        } else {
            stream_loop_winusb(ready_promise);
        }
        running.store(false, std::memory_order_release);
    }
};

WinUsbUac2Streamer::WinUsbUac2Streamer()
    : impl_(std::make_unique<Impl>()) {}

WinUsbUac2Streamer::~WinUsbUac2Streamer() {
    close();
}

bool WinUsbUac2Streamer::open(const IsoStreamConfig& cfg, std::string& err) {
    close();
    err.clear();

    if (cfg.sample_rate == 0 || cfg.urb_ms == 0 || cfg.buffer_ms == 0) {
        err = "Invalid IsoStreamConfig: sample_rate, buffer_ms, and urb_ms must be > 0.";
        return false;
    }

    impl_->cfg = cfg;
    impl_->backend = DriverBackend::None;
    impl_->backend_warning_msg.clear();

    std::string non_supported_note;
    std::vector<UsbDeviceCandidate> candidates =
        find_usb_candidate_paths(cfg.vid, cfg.pid, cfg.mi, non_supported_note);
    if (candidates.empty()) {
        if (!non_supported_note.empty()) {
            err = non_supported_note + " Open Anti-Pop DAC Configurator to bind libusbK to the audio interface.";
        } else {
            std::ostringstream oss;
            oss << "No libusbK/WinUSB interface found for VID_"
                << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << cfg.vid
                << "&PID_" << std::setw(4) << std::setfill('0') << cfg.pid;
            if (cfg.mi >= 0) {
                oss << "&MI_" << std::setw(2) << std::setfill('0') << (cfg.mi & 0xFF);
            }
            oss << ". Check USB connection and bind libusbK in Anti-Pop DAC Configurator.";
            err = oss.str();
        }
        return false;
    }

    std::string last_open_err;
    for (const auto& cand : candidates) {
        if (cand.backend == DriverBackend::LibusbK) {
            std::string dll_err;
            if (!impl_->libusbk.load(dll_err)) {
                last_open_err = dll_err;
                continue;
            }
            HANDLE h = CreateFileW(
                cand.path.c_str(),
                GENERIC_WRITE | GENERIC_READ,
                FILE_SHARE_WRITE | FILE_SHARE_READ,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                last_open_err = "CreateFileW(libusbK) failed: " + format_win32_error(GetLastError());
                impl_->libusbk.unload();
                continue;
            }
            KUSB_HANDLE kh = nullptr;
            if (!impl_->libusbk.UsbK_Initialize(h, &kh)) {
                last_open_err = "UsbK_Initialize failed: " + format_win32_error(GetLastError());
                CloseHandle(h);
                impl_->libusbk.unload();
                continue;
            }
            impl_->dev_handle = h;
            impl_->kusb_handle = kh;
            impl_->backend = DriverBackend::LibusbK;
            break;
        } else {
            HANDLE h = CreateFileW(
                cand.path.c_str(),
                GENERIC_WRITE | GENERIC_READ,
                FILE_SHARE_WRITE | FILE_SHARE_READ,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                last_open_err = "CreateFileW(WinUSB) failed: " + format_win32_error(GetLastError());
                continue;
            }
            WINUSB_INTERFACE_HANDLE wusb = nullptr;
            if (!WinUsb_Initialize(h, &wusb)) {
                last_open_err = "WinUsb_Initialize failed: " + format_win32_error(GetLastError());
                CloseHandle(h);
                continue;
            }
            impl_->dev_handle = h;
            impl_->winusb_handle = wusb;
            impl_->backend = DriverBackend::WinUsb;
            break;
        }
    }

    if (impl_->backend == DriverBackend::None) {
        err = last_open_err.empty() ? "Failed to initialize USB device." : last_open_err;
        return false;
    }

    if (impl_->backend == DriverBackend::WinUsb) {
        UCHAR speed = HighSpeed;
        ULONG speed_len = sizeof(speed);
        if (WinUsb_QueryDeviceInformation(impl_->winusb_handle, DEVICE_SPEED, &speed_len, &speed)) {
            impl_->is_high_speed = (speed >= HighSpeed);
        } else {
            impl_->is_high_speed = true;
        }
    } else {
        // UAC2 devices (including Echo-A) operate at High-Speed (125 us microframes).
        impl_->is_high_speed = true;
    }

    std::vector<uint8_t> raw_cfg;
    if (impl_->backend == DriverBackend::LibusbK) {
        uint8_t cfg_hdr[9]{};
        UINT xfer = 0;
        if (!impl_->libusbk.UsbK_GetDescriptor(
                impl_->kusb_handle, 0x02u, 0, 0, cfg_hdr, sizeof(cfg_hdr), &xfer) ||
            xfer < 9) {
            err = "UsbK_GetDescriptor(config header) failed: " + format_win32_error(GetLastError());
            close();
            return false;
        }
        const uint16_t total_len =
            static_cast<uint16_t>(cfg_hdr[2]) | (static_cast<uint16_t>(cfg_hdr[3]) << 8u);
        if (total_len < 9) {
            err = "Invalid configuration descriptor total length (" + std::to_string(total_len) + ").";
            close();
            return false;
        }
        raw_cfg.assign(total_len, 0);
        if (!impl_->libusbk.UsbK_GetDescriptor(
                impl_->kusb_handle, 0x02u, 0, 0, raw_cfg.data(), static_cast<UINT>(raw_cfg.size()), &xfer) ||
            xfer < 9) {
            err = "UsbK_GetDescriptor(full config) failed: " + format_win32_error(GetLastError());
            close();
            return false;
        }
        raw_cfg.resize(xfer);
    } else {
        uint8_t cfg_hdr[9]{};
        ULONG xfer = 0;
        if (!WinUsb_GetDescriptor(impl_->winusb_handle, 0x02u, 0, 0, cfg_hdr, sizeof(cfg_hdr), &xfer) ||
            xfer < 9) {
            err = "WinUsb_GetDescriptor(config header) failed: " + format_win32_error(GetLastError());
            close();
            return false;
        }
        const uint16_t total_len =
            static_cast<uint16_t>(cfg_hdr[2]) | (static_cast<uint16_t>(cfg_hdr[3]) << 8u);
        if (total_len < 9) {
            err = "Invalid configuration descriptor total length (" + std::to_string(total_len) + ").";
            close();
            return false;
        }
        raw_cfg.assign(total_len, 0);
        if (!WinUsb_GetDescriptor(
                impl_->winusb_handle, 0x02u, 0, 0, raw_cfg.data(), static_cast<ULONG>(raw_cfg.size()), &xfer) ||
            xfer < 9) {
            err = "WinUsb_GetDescriptor(full config) failed: " + format_win32_error(GetLastError());
            close();
            return false;
        }
        raw_cfg.resize(xfer);
    }

    if (!parse_uac2_config_descriptor(raw_cfg.data(), raw_cfg.size(), impl_->topology, err)) {
        close();
        return false;
    }

    if (impl_->backend == DriverBackend::LibusbK && !impl_->topology.playback_alts.empty()) {
        // Infer Full-Speed vs High-Speed from max_packet_size if bInterval > 0 and max_pkt <= 1023?
        // Note: HS UAC2 uses bInterval=1 (125 us). Only if all alts look Full-Speed (bInterval==1,
        // max_pkt >= rate * ch * subslot / 1000 and > 512 with no HS sync) would FS apply.
        impl_->is_high_speed = true;
    }

    const auto& alts = impl_->topology.playback_alts;
    auto best_it = std::max_element(alts.begin(), alts.end(), [&](const auto& a, const auto& b) {
        return score_alt_setting(a, cfg.sample_rate, impl_->is_high_speed) <
               score_alt_setting(b, cfg.sample_rate, impl_->is_high_speed);
    });
    impl_->chosen_alt = *best_it;

    if (impl_->backend == DriverBackend::LibusbK) {
        if (!impl_->resolve_as_interface_libusbk(impl_->chosen_alt.interface_num, err)) {
            close();
            return false;
        }
    } else {
        if (!impl_->resolve_as_interface_winusb(impl_->chosen_alt.interface_num, err)) {
            close();
            return false;
        }
    }

    if (!impl_->send_clock_rate(cfg.sample_rate, err)) {
        close();
        return false;
    }

    impl_->configure_feature_unit(cfg.volume_db);

    if (impl_->backend == DriverBackend::LibusbK) {
        if (!impl_->libusbk.UsbK_SetAltInterface(
                impl_->kusb_as_handle,
                impl_->chosen_alt.interface_num,
                FALSE,
                impl_->chosen_alt.alt_setting)) {
            err = "UsbK_SetAltInterface(" +
                  std::to_string(impl_->chosen_alt.interface_num) + ", alt=" +
                  std::to_string(impl_->chosen_alt.alt_setting) + ") failed: " +
                  format_win32_error(GetLastError());
            close();
            return false;
        }
        impl_->has_fb_pipe = (impl_->chosen_alt.ep_fb_addr != 0);

        if (impl_->libusbk.UsbK_SetPowerPolicy != nullptr) {
            UCHAR auto_suspend = 0;
            impl_->libusbk.UsbK_SetPowerPolicy(
                impl_->kusb_handle, 0x81 /*AUTO_SUSPEND*/, sizeof(auto_suspend), &auto_suspend);
        }
        impl_->libusbk.UsbK_ResetPipe(impl_->kusb_as_handle, impl_->chosen_alt.ep_out_addr);
        if (impl_->libusbk.UsbK_SetPipePolicy != nullptr) {
            UCHAR one = 1;
            impl_->libusbk.UsbK_SetPipePolicy(
                impl_->kusb_as_handle, impl_->chosen_alt.ep_out_addr,
                0x09 /*RESET_PIPE_ON_RESUME*/, sizeof(one), &one);
            impl_->libusbk.UsbK_SetPipePolicy(
                impl_->kusb_as_handle, impl_->chosen_alt.ep_out_addr,
                0x21 /*ISO_ALWAYS_START_ASAP*/, sizeof(one), &one);
            USHORT iso_lat = impl_->is_high_speed ? 32u : 8u;
            impl_->libusbk.UsbK_SetPipePolicy(
                impl_->kusb_as_handle, impl_->chosen_alt.ep_out_addr,
                0x20 /*ISO_START_LATENCY*/, sizeof(iso_lat), &iso_lat);
        }
    } else {
        if (!WinUsb_SetCurrentAlternateSetting(impl_->as_handle, impl_->chosen_alt.alt_setting)) {
            err = "WinUsb_SetCurrentAlternateSetting(" +
                  std::to_string(impl_->chosen_alt.alt_setting) + ") failed: " +
                  format_win32_error(GetLastError());
            close();
            return false;
        }

        bool found_out = false;
        impl_->has_fb_pipe = false;
        for (UCHAR pipe_idx = 0;; ++pipe_idx) {
            WINUSB_PIPE_INFORMATION_EX pinfo{};
            if (!WinUsb_QueryPipeEx(impl_->as_handle, impl_->chosen_alt.alt_setting, pipe_idx, &pinfo)) {
                const DWORD gle = GetLastError();
                if (gle == ERROR_NO_MORE_ITEMS) {
                    break;
                }
                err = "WinUsb_QueryPipeEx(" + std::to_string(pipe_idx) + ") failed: " +
                      format_win32_error(gle);
                close();
                return false;
            }
            if (pinfo.PipeType == UsbdPipeTypeIsochronous && pinfo.PipeId == impl_->chosen_alt.ep_out_addr) {
                impl_->out_pipe = pinfo;
                found_out = true;
            } else if (pinfo.PipeType == UsbdPipeTypeIsochronous &&
                       impl_->chosen_alt.ep_fb_addr != 0 &&
                       pinfo.PipeId == impl_->chosen_alt.ep_fb_addr) {
                impl_->fb_pipe = pinfo;
                impl_->has_fb_pipe = true;
            }
        }

        if (!found_out) {
            err = "Isochronous OUT pipe not found on selected alternate setting.";
            close();
            return false;
        }

        const uint32_t ips = intervals_per_second_for(impl_->chosen_alt.b_interval, impl_->is_high_speed);
        const uint32_t nominal_bpi =
            (static_cast<uint64_t>(cfg.sample_rate) * impl_->chosen_alt.channels * impl_->chosen_alt.subslot_size +
             ips - 1u) /
            ips;
        if (impl_->out_pipe.MaximumBytesPerInterval > nominal_bpi) {
            std::ostringstream warn_ss;
            warn_ss << "Opened on WinUSB fallback with MaximumBytesPerInterval="
                    << impl_->out_pipe.MaximumBytesPerInterval << " > nominal " << nominal_bpi
                    << " B/interval; switch the DAC audio interface to libusbK in Anti-Pop DAC Configurator for exact "
                    << cfg.sample_rate << " Hz microframe pacing.";
            impl_->backend_warning_msg = warn_ss.str();
            std::cerr << "[WARN] " << impl_->backend_warning_msg << "\n";
        }
    }

    {
        std::lock_guard<std::mutex> lk(impl_->stats_mutex);
        impl_->stats = IsoStats{};
    }
    impl_->feedback_hz.store(0.0, std::memory_order_release);
    impl_->opened = true;
    return true;
}

bool WinUsbUac2Streamer::start(AudioFillCallback cb, std::string& err) {
    err.clear();
    if (!impl_->opened) {
        err = "WinUsbUac2Streamer::start called before open().";
        return false;
    }
    if (impl_->running.load(std::memory_order_acquire)) {
        err = "WinUsbUac2Streamer is already running.";
        return false;
    }
    if (!cb) {
        err = "AudioFillCallback cannot be empty.";
        return false;
    }

    impl_->callback = std::move(cb);
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->fatal_error.store(false, std::memory_order_release);

    const uint32_t out_max_pkt = (impl_->backend == DriverBackend::WinUsb &&
                                  impl_->out_pipe.MaximumBytesPerInterval > 0)
        ? impl_->out_pipe.MaximumBytesPerInterval
        : impl_->chosen_alt.max_packet_size;

    impl_->layout = compute_iso_buffer_layout(
        impl_->cfg.sample_rate,
        impl_->cfg.buffer_ms,
        impl_->cfg.urb_ms,
        impl_->chosen_alt.channels,
        impl_->chosen_alt.subslot_size,
        out_max_pkt,
        impl_->chosen_alt.b_interval,
        impl_->is_high_speed);

    impl_->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (impl_->stop_event == nullptr) {
        err = "CreateEventW(stop_event) failed: " + format_win32_error(GetLastError());
        impl_->cleanup_iso_resources();
        return false;
    }

    if (impl_->backend == DriverBackend::LibusbK) {
        std::vector<uint16_t> probe_pkts;
        double probe_accum = 0.0;
        build_iso_packet_schedule(
            impl_->cfg.sample_rate,
            impl_->cfg.urb_ms,
            impl_->chosen_alt.b_interval,
            impl_->is_high_speed,
            impl_->layout.bytes_per_frame,
            probe_accum,
            probe_pkts);
        const int num_packets = static_cast<int>(std::max<size_t>(1u, probe_pkts.size()));
        const size_t slot_buf_bytes = std::max<size_t>(
            impl_->layout.max_audio_bytes_per_urb,
            static_cast<size_t>(num_packets) * impl_->chosen_alt.max_packet_size);

        impl_->kiso_slots.resize(impl_->layout.num_urbs);
        for (size_t i = 0; i < impl_->kiso_slots.size(); ++i) {
            auto& slot = impl_->kiso_slots[i];
            slot.buf.assign(slot_buf_bytes, 0);
            slot.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (slot.ov.hEvent == nullptr) {
                err = "CreateEventW(libusbK URB slot) failed: " + format_win32_error(GetLastError());
                impl_->cleanup_iso_resources();
                return false;
            }
            if (!impl_->libusbk.IsoK_Init(&slot.iso_ctx, num_packets, 0) || slot.iso_ctx == nullptr) {
                err = "IsoK_Init(OUT) failed: " + format_win32_error(GetLastError());
                impl_->cleanup_iso_resources();
                return false;
            }
            slot.iso_ctx->Flags = 0;
            slot.iso_ctx->StartFrame = 0;
        }

        if (impl_->has_fb_pipe) {
            const uint16_t fb_stride = impl_->is_high_speed ? 4 : 3;
            impl_->kiso_fb_slots.resize(2);
            for (auto& fb : impl_->kiso_fb_slots) {
                fb.pkt_stride = fb_stride;
                fb.buf.assign(static_cast<size_t>(fb_stride) * Impl::KisoFbSlot::kPacketsPerRead, 0);
                fb.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (fb.ov.hEvent == nullptr) {
                    err = "CreateEventW(libusbK FB slot) failed: " + format_win32_error(GetLastError());
                    impl_->cleanup_iso_resources();
                    return false;
                }
                if (!impl_->libusbk.IsoK_Init(&fb.iso_ctx, Impl::KisoFbSlot::kPacketsPerRead, 0) ||
                    fb.iso_ctx == nullptr) {
                    err = "IsoK_Init(FB) failed: " + format_win32_error(GetLastError());
                    impl_->cleanup_iso_resources();
                    return false;
                }
            }
        }
    } else {
        impl_->urb_slots.resize(impl_->layout.num_urbs);
        for (size_t i = 0; i < impl_->urb_slots.size(); ++i) {
            auto& slot = impl_->urb_slots[i];
            slot.buf.assign(impl_->layout.aligned_buffer_bytes, 0);
            slot.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (slot.ov.hEvent == nullptr) {
                err = "CreateEventW(URB slot) failed: " + format_win32_error(GetLastError());
                impl_->cleanup_iso_resources();
                return false;
            }
            if (!WinUsb_RegisterIsochBuffer(
                    impl_->as_handle,
                    impl_->out_pipe.PipeId,
                    slot.buf.data(),
                    static_cast<ULONG>(slot.buf.size()),
                    &slot.reg_handle)) {
                err = "WinUsb_RegisterIsochBuffer(OUT) failed: " + format_win32_error(GetLastError());
                impl_->cleanup_iso_resources();
                return false;
            }
        }

        if (impl_->has_fb_pipe) {
            const ULONG fb_pkt_stride = std::max<ULONG>(4u, impl_->fb_pipe.MaximumBytesPerInterval);
            impl_->fb_slots.resize(2);
            for (auto& fb : impl_->fb_slots) {
                fb.pkt_stride = fb_pkt_stride;
                fb.buf.assign(static_cast<size_t>(fb_pkt_stride) * Impl::FbSlot::kPacketsPerRead, 0);
                fb.pkts.resize(Impl::FbSlot::kPacketsPerRead);
                fb.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (fb.ov.hEvent == nullptr) {
                    err = "CreateEventW(FB slot) failed: " + format_win32_error(GetLastError());
                    impl_->cleanup_iso_resources();
                    return false;
                }
                if (!WinUsb_RegisterIsochBuffer(
                        impl_->as_handle,
                        impl_->fb_pipe.PipeId,
                        fb.buf.data(),
                        static_cast<ULONG>(fb.buf.size()),
                        &fb.reg_handle)) {
                    err = "WinUsb_RegisterIsochBuffer(FB) failed: " + format_win32_error(GetLastError());
                    impl_->cleanup_iso_resources();
                    return false;
                }
            }
        }
    }

    std::promise<std::string> ready_promise;
    std::future<std::string> ready_future = ready_promise.get_future();

    impl_->running.store(true, std::memory_order_release);
    impl_->worker_thread = std::thread([this, &ready_promise]() {
        impl_->stream_loop(ready_promise);
    });

    std::string start_err = ready_future.get();
    if (!start_err.empty()) {
        err = start_err;
        stop();
        return false;
    }

    return true;
}

void WinUsbUac2Streamer::stop() {
    if (!impl_->running.load(std::memory_order_acquire) && !impl_->worker_thread.joinable()) {
        impl_->cleanup_iso_resources();
        return;
    }

    impl_->stop_requested.store(true, std::memory_order_release);
    if (impl_->stop_event != nullptr) {
        SetEvent(impl_->stop_event);
    }

    if (impl_->worker_thread.joinable()) {
        impl_->worker_thread.join();
    }

    impl_->running.store(false, std::memory_order_release);
    impl_->cleanup_iso_resources();
}

void WinUsbUac2Streamer::close() {
    stop();

    if (impl_->backend == DriverBackend::LibusbK) {
        if (impl_->kusb_as_handle != nullptr) {
            if (impl_->libusbk.UsbK_SetAltInterface != nullptr) {
                impl_->libusbk.UsbK_SetAltInterface(
                    impl_->kusb_as_handle, impl_->chosen_alt.interface_num, FALSE, 0);
            }
            if (impl_->as_handle_owned && impl_->libusbk.UsbK_Free != nullptr) {
                impl_->libusbk.UsbK_Free(impl_->kusb_as_handle);
            }
            impl_->kusb_as_handle = nullptr;
            impl_->as_handle_owned = false;
        }
        if (impl_->kusb_handle != nullptr) {
            if (impl_->libusbk.UsbK_Free != nullptr) {
                impl_->libusbk.UsbK_Free(impl_->kusb_handle);
            }
            impl_->kusb_handle = nullptr;
        }
    } else {
        if (impl_->as_handle != nullptr) {
            WinUsb_SetCurrentAlternateSetting(impl_->as_handle, 0);
            if (impl_->as_handle_owned) {
                WinUsb_Free(impl_->as_handle);
            }
            impl_->as_handle = nullptr;
            impl_->as_handle_owned = false;
        }
        if (impl_->winusb_handle != nullptr) {
            WinUsb_Free(impl_->winusb_handle);
            impl_->winusb_handle = nullptr;
        }
    }

    if (impl_->dev_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(impl_->dev_handle);
        impl_->dev_handle = INVALID_HANDLE_VALUE;
    }

    impl_->libusbk.unload();
    impl_->backend = DriverBackend::None;
    impl_->backend_warning_msg.clear();
    impl_->cfg = IsoStreamConfig{};
    impl_->topology = Uac2Topology{};
    impl_->chosen_alt = Uac2AltSetting{};
    impl_->layout = IsoBufferLayout{};
    impl_->out_pipe = WINUSB_PIPE_INFORMATION_EX{};
    impl_->fb_pipe = WINUSB_PIPE_INFORMATION_EX{};
    impl_->callback = nullptr;
    impl_->is_high_speed = true;
    impl_->opened = false;
    impl_->has_fb_pipe = false;
    impl_->running.store(false, std::memory_order_release);
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->fatal_error.store(false, std::memory_order_release);
    impl_->feedback_hz.store(0.0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(impl_->stats_mutex);
        impl_->stats = IsoStats{};
    }
}

IsoStats WinUsbUac2Streamer::stats() const {
    std::lock_guard<std::mutex> lk(impl_->stats_mutex);
    return impl_->stats;
}

const Uac2Topology& WinUsbUac2Streamer::topology() const {
    return impl_->topology;
}

std::string WinUsbUac2Streamer::backend_name() const {
    switch (impl_->backend) {
        case DriverBackend::LibusbK: return "libusbK";
        case DriverBackend::WinUsb:  return "WinUSB";
        case DriverBackend::None:    return "none";
    }
    return "none";
}

std::string WinUsbUac2Streamer::backend_warning() const {
    return impl_->backend_warning_msg;
}

bool WinUsbUac2Streamer::is_running() const {
    return impl_->running.load(std::memory_order_acquire);
}

bool WinUsbUac2Streamer::has_fatal_error() const {
    return impl_->fatal_error.load(std::memory_order_acquire);
}

} // namespace echoa
