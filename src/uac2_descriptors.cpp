#include "uac2_descriptors.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <usbiodef.h>
#include <usbioctl.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <iomanip>
#include <queue>
#include <set>
#include <sstream>
#include <tuple>

namespace echoa {

namespace {

// {f18a0e88-c30c-11d0-8815-00a0c906bed8}
constexpr GUID kGuidDevInterfaceUsbHub = {
    0xf18a0e88, 0xc30c, 0x11d0, {0x88, 0x15, 0x00, 0xa0, 0xc9, 0x06, 0xbe, 0xd8}
};

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

Uac2SyncType decode_sync_type(uint8_t bm_attributes) {
    switch ((bm_attributes >> 2) & 0x03u) {
        case 0: return Uac2SyncType::None;
        case 1: return Uac2SyncType::Async;
        case 2: return Uac2SyncType::Adaptive;
        case 3: return Uac2SyncType::Sync;
        default: return Uac2SyncType::None;
    }
}

const char* sync_type_name(Uac2SyncType t) {
    switch (t) {
        case Uac2SyncType::None:     return "None";
        case Uac2SyncType::Async:    return "Async";
        case Uac2SyncType::Adaptive: return "Adaptive";
        case Uac2SyncType::Sync:     return "Sync";
    }
    return "Unknown";
}

std::wstring to_lower_w(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return s;
}

std::wstring to_upper_w(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towupper(c));
    }
    return s;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_ascii(std::string s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string wide_to_utf8_local(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                  nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), len, nullptr, nullptr);
    return out;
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

struct HandleGuard {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~HandleGuard() {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) {
            CloseHandle(h);
        }
    }
    HandleGuard() = default;
    explicit HandleGuard(HANDLE handle) : h(handle) {}
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
};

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

struct AcFeatureUnitInfo {
    uint8_t unit_id = 0;
    uint8_t source_id = 0;
};

struct AcInputTerminalInfo {
    uint8_t term_id = 0;
    uint16_t term_type = 0;
    uint8_t clock_source_id = 0;
};

struct AcOutputTerminalInfo {
    uint8_t term_id = 0;
    uint16_t term_type = 0;
    uint8_t source_id = 0;
    uint8_t clock_source_id = 0;
};

bool fetch_config_descriptor_from_hub(
    HANDLE hub_handle,
    ULONG port_index,
    UCHAR config_index,
    std::vector<uint8_t>& raw_cfg,
    std::string& err)
{
    constexpr DWORD kHeaderSize = sizeof(USB_DESCRIPTOR_REQUEST);
    std::vector<uint8_t> req_buf(kHeaderSize + 9, 0);
    auto* req = reinterpret_cast<USB_DESCRIPTOR_REQUEST*>(req_buf.data());
    req->ConnectionIndex = port_index;
    req->SetupPacket.bmRequest = 0x80; // Device-to-Host, Standard, Device
    req->SetupPacket.bRequest = 0x06;  // GET_DESCRIPTOR
    req->SetupPacket.wValue = static_cast<USHORT>((0x02u << 8) | config_index);
    req->SetupPacket.wIndex = 0;
    req->SetupPacket.wLength = 9;

    DWORD bytes_returned = 0;
    if (!DeviceIoControl(
            hub_handle,
            IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION,
            req_buf.data(),
            static_cast<DWORD>(req_buf.size()),
            req_buf.data(),
            static_cast<DWORD>(req_buf.size()),
            &bytes_returned,
            nullptr)) {
        err = "IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION (header) failed: " +
              format_win32_error(GetLastError());
        return false;
    }

    if (bytes_returned < kHeaderSize + 9) {
        err = "Short configuration descriptor header returned from USB hub.";
        return false;
    }

    const uint8_t* cfg_hdr = req_buf.data() + kHeaderSize;
    const uint16_t total_len = read_le16(cfg_hdr + 2);
    if (total_len < 9) {
        err = "Invalid configuration descriptor wTotalLength (" + std::to_string(total_len) + ").";
        return false;
    }

    req_buf.assign(kHeaderSize + total_len, 0);
    req = reinterpret_cast<USB_DESCRIPTOR_REQUEST*>(req_buf.data());
    req->ConnectionIndex = port_index;
    req->SetupPacket.bmRequest = 0x80;
    req->SetupPacket.bRequest = 0x06;
    req->SetupPacket.wValue = static_cast<USHORT>((0x02u << 8) | config_index);
    req->SetupPacket.wIndex = 0;
    req->SetupPacket.wLength = total_len;

    bytes_returned = 0;
    if (!DeviceIoControl(
            hub_handle,
            IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION,
            req_buf.data(),
            static_cast<DWORD>(req_buf.size()),
            req_buf.data(),
            static_cast<DWORD>(req_buf.size()),
            &bytes_returned,
            nullptr)) {
        err = "IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION (full) failed: " +
              format_win32_error(GetLastError());
        return false;
    }

    if (bytes_returned < kHeaderSize + 9) {
        err = "Short full configuration descriptor returned from USB hub.";
        return false;
    }

    const size_t avail = static_cast<size_t>(bytes_returned - kHeaderSize);
    const size_t copy_len = std::min<size_t>(avail, total_len);
    raw_cfg.assign(req_buf.begin() + kHeaderSize, req_buf.begin() + kHeaderSize + copy_len);
    return true;
}

std::string fetch_string_descriptor_from_hub(
    HANDLE hub_handle,
    ULONG port_index,
    UCHAR string_index)
{
    if (string_index == 0) {
        return {};
    }

    constexpr DWORD kHeaderSize = sizeof(USB_DESCRIPTOR_REQUEST);
    constexpr DWORD kMaxStrPayload = 256;
    auto query_lang = [&](USHORT lang_id) -> std::string {
        std::vector<uint8_t> req_buf(kHeaderSize + kMaxStrPayload, 0);
        auto* req = reinterpret_cast<USB_DESCRIPTOR_REQUEST*>(req_buf.data());
        req->ConnectionIndex = port_index;
        req->SetupPacket.bmRequest = 0x80;
        req->SetupPacket.bRequest = 0x06;
        req->SetupPacket.wValue = static_cast<USHORT>((0x03u << 8) | string_index);
        req->SetupPacket.wIndex = lang_id;
        req->SetupPacket.wLength = static_cast<USHORT>(kMaxStrPayload - 2);

        DWORD bytes_returned = 0;
        if (!DeviceIoControl(
                hub_handle,
                IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION,
                req_buf.data(),
                static_cast<DWORD>(req_buf.size()),
                req_buf.data(),
                static_cast<DWORD>(req_buf.size()),
                &bytes_returned,
                nullptr)) {
            return {};
        }

        if (bytes_returned < kHeaderSize + 2) {
            return {};
        }
        const uint8_t* desc = req_buf.data() + kHeaderSize;
        const size_t payload_avail = static_cast<size_t>(bytes_returned - kHeaderSize);
        const uint8_t bLength = desc[0];
        const uint8_t bType = desc[1];
        if (bType != 0x03u || bLength < 2 || bLength > payload_avail) {
            return {};
        }
        const size_t wchar_count = static_cast<size_t>(bLength - 2) / 2u;
        if (wchar_count == 0) {
            return {};
        }
        std::wstring wide;
        wide.reserve(wchar_count);
        for (size_t i = 0; i < wchar_count; ++i) {
            uint16_t ch = read_le16(desc + 2 + i * 2);
            if (ch == 0) {
                break;
            }
            wide.push_back(static_cast<wchar_t>(ch));
        }
        return trim_ascii(wide_to_utf8_local(wide));
    };

    std::string out = query_lang(0x0409);
    if (out.empty()) {
        out = query_lang(0x0000);
    }
    return out;
}

struct SetupUsbNode {
    std::wstring instance_id_upper;
    std::string instance_id;
    std::string service;
    std::string service_upper;
    std::string friendly_name;
    std::string driver_inf;
    int16_t parsed_mi = -1; // -1 if no &MI_XX
};

int16_t parse_mi_from_instance(const std::wstring& inst_upper) {
    size_t pos = inst_upper.find(L"&MI_");
    if (pos == std::wstring::npos || pos + 6 > inst_upper.size()) {
        return -1;
    }
    wchar_t c0 = inst_upper[pos + 4];
    wchar_t c1 = inst_upper[pos + 5];
    if (!std::iswxdigit(c0) || !std::iswxdigit(c1)) {
        return -1;
    }
    wchar_t hex[3] = {c0, c1, L'\0'};
    unsigned long val = std::wcstoul(hex, nullptr, 16);
    if (val > 255ul) {
        return -1;
    }
    return static_cast<int16_t>(val);
}

std::string read_dev_string_prop(HDEVINFO devs, SP_DEVINFO_DATA& dev_data, DWORD prop) {
    wchar_t buf[512]{};
    DWORD reg_type = 0;
    if (SetupDiGetDeviceRegistryPropertyW(
            devs,
            &dev_data,
            prop,
            &reg_type,
            reinterpret_cast<PBYTE>(buf),
            sizeof(buf) - sizeof(wchar_t),
            nullptr)) {
        return trim_ascii(wide_to_utf8_local(buf));
    }
    return {};
}

std::string read_driver_inf_path(HDEVINFO devs, SP_DEVINFO_DATA& dev_data) {
    HKEY raw_key = SetupDiOpenDevRegKey(devs, &dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
    if (raw_key == INVALID_HANDLE_VALUE || raw_key == nullptr) {
        return {};
    }
    RegKeyGuard key(raw_key);
    wchar_t buf[260]{};
    DWORD type = 0;
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    if (RegQueryValueExW(key.h, L"InfPath", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        return trim_ascii(wide_to_utf8_local(buf));
    }
    return {};
}

std::vector<SetupUsbNode> enumerate_present_usb_nodes() {
    std::vector<SetupUsbNode> nodes;
    DevInfoGuard usb_devs(SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES));
    if (usb_devs.h == INVALID_HANDLE_VALUE) {
        return nodes;
    }

    SP_DEVINFO_DATA dev_data{};
    dev_data.cbSize = sizeof(dev_data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(usb_devs.h, i, &dev_data); ++i) {
        wchar_t id_buf[512]{};
        if (!SetupDiGetDeviceInstanceIdW(usb_devs.h, &dev_data, id_buf, 512, nullptr)) {
            continue;
        }
        SetupUsbNode node;
        node.instance_id = wide_to_utf8_local(id_buf);
        node.instance_id_upper = to_upper_w(id_buf);
        node.parsed_mi = parse_mi_from_instance(node.instance_id_upper);
        node.service = read_dev_string_prop(usb_devs.h, dev_data, SPDRP_SERVICE);
        node.service_upper = node.service;
        for (char& ch : node.service_upper) {
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        }
        node.friendly_name = read_dev_string_prop(usb_devs.h, dev_data, SPDRP_FRIENDLYNAME);
        if (node.friendly_name.empty()) {
            node.friendly_name = read_dev_string_prop(usb_devs.h, dev_data, SPDRP_DEVICEDESC);
        }
        node.driver_inf = read_driver_inf_path(usb_devs.h, dev_data);
        nodes.push_back(std::move(node));
    }
    return nodes;
}

template <typename Callback>
bool traverse_usb_hubs(Callback&& on_device, std::string& err) {
    err.clear();
    DevInfoGuard dev_info(SetupDiGetClassDevsW(
        &kGuidDevInterfaceUsbHub,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE));

    if (dev_info.h == INVALID_HANDLE_VALUE) {
        err = "SetupDiGetClassDevsW(USB_HUB) failed: " + format_win32_error(GetLastError());
        return false;
    }

    std::queue<std::wstring> hub_queue;
    std::set<std::wstring> visited_hubs;

    SP_DEVICE_INTERFACE_DATA if_data{};
    if_data.cbSize = sizeof(if_data);
    for (DWORD idx = 0;
         SetupDiEnumDeviceInterfaces(dev_info.h, nullptr, &kGuidDevInterfaceUsbHub, idx, &if_data);
         ++idx) {
        DWORD req_size = 0;
        SetupDiGetDeviceInterfaceDetailW(dev_info.h, &if_data, nullptr, 0, &req_size, nullptr);
        if (req_size == 0) {
            continue;
        }
        std::vector<uint8_t> detail_buf(req_size, 0);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(dev_info.h, &if_data, detail, req_size, nullptr, nullptr)) {
            std::wstring path(detail->DevicePath);
            std::wstring key = to_lower_w(path);
            if (visited_hubs.insert(key).second) {
                hub_queue.push(std::move(path));
            }
        }
    }

    while (!hub_queue.empty()) {
        std::wstring hub_path = std::move(hub_queue.front());
        hub_queue.pop();

        HandleGuard hub(CreateFileW(
            hub_path.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_WRITE | FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr));
        if (hub.h == INVALID_HANDLE_VALUE) {
            hub.h = CreateFileW(
                hub_path.c_str(),
                0,
                FILE_SHARE_WRITE | FILE_SHARE_READ,
                nullptr,
                OPEN_EXISTING,
                0,
                nullptr);
        }
        if (hub.h == INVALID_HANDLE_VALUE) {
            continue;
        }

        USB_NODE_INFORMATION node_info{};
        node_info.NodeType = UsbHub;
        DWORD bytes_returned = 0;
        if (!DeviceIoControl(
                hub.h,
                IOCTL_USB_GET_NODE_INFORMATION,
                &node_info,
                sizeof(node_info),
                &node_info,
                sizeof(node_info),
                &bytes_returned,
                nullptr)) {
            continue;
        }

        const ULONG num_ports = node_info.u.HubInformation.HubDescriptor.bNumberOfPorts;
        for (ULONG port = 1; port <= num_ports; ++port) {
            constexpr size_t kConnBufSize = sizeof(USB_NODE_CONNECTION_INFORMATION_EX) + 32 * sizeof(USB_PIPE_INFO);
            std::vector<uint8_t> conn_buf(kConnBufSize, 0);
            auto* conn = reinterpret_cast<USB_NODE_CONNECTION_INFORMATION_EX*>(conn_buf.data());
            conn->ConnectionIndex = port;

            bytes_returned = 0;
            if (!DeviceIoControl(
                    hub.h,
                    IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX,
                    conn_buf.data(),
                    static_cast<DWORD>(conn_buf.size()),
                    conn_buf.data(),
                    static_cast<DWORD>(conn_buf.size()),
                    &bytes_returned,
                    nullptr)) {
                continue;
            }

            if (conn->ConnectionStatus != DeviceConnected) {
                continue;
            }

            if (conn->DeviceIsHub) {
                USB_NODE_CONNECTION_NAME name_req{};
                name_req.ConnectionIndex = port;
                DWORD name_bytes = 0;
                if (DeviceIoControl(
                        hub.h,
                        IOCTL_USB_GET_NODE_CONNECTION_NAME,
                        &name_req,
                        sizeof(name_req),
                        &name_req,
                        sizeof(name_req),
                        &name_bytes,
                        nullptr) &&
                    name_req.ActualLength >= sizeof(USB_NODE_CONNECTION_NAME)) {
                    std::vector<uint8_t> ext_buf(name_req.ActualLength, 0);
                    auto* ext_name = reinterpret_cast<USB_NODE_CONNECTION_NAME*>(ext_buf.data());
                    ext_name->ConnectionIndex = port;
                    if (DeviceIoControl(
                            hub.h,
                            IOCTL_USB_GET_NODE_CONNECTION_NAME,
                            ext_buf.data(),
                            static_cast<DWORD>(ext_buf.size()),
                            ext_buf.data(),
                            static_cast<DWORD>(ext_buf.size()),
                            &name_bytes,
                            nullptr)) {
                        std::wstring ext_path = L"\\\\.\\" + std::wstring(ext_name->NodeName);
                        std::wstring key = to_lower_w(ext_path);
                        if (visited_hubs.insert(key).second) {
                            hub_queue.push(std::move(ext_path));
                        }
                    }
                }
                continue;
            }

            if (on_device(hub.h, port, *conn)) {
                return true;
            }
        }
    }

    return true;
}

std::wstring format_vid_pid_w(uint16_t vid, uint16_t pid) {
    std::wostringstream oss;
    oss << L"VID_" << std::hex << std::uppercase << std::setw(4) << std::setfill(L'0') << vid
        << L"&PID_" << std::setw(4) << std::setfill(L'0') << pid;
    return oss.str();
}

std::wstring format_mi_suffix_w(int16_t mi) {
    std::wostringstream oss;
    oss << L"&MI_" << std::hex << std::uppercase << std::setw(2) << std::setfill(L'0')
        << (mi & 0xFF);
    return oss.str();
}

bool is_generic_usb_name(const std::string& name) {
    const std::string low = to_lower_ascii(trim_ascii(name));
    return low.empty() ||
           low == "(standard usb audio)" ||
           low == "usb audio device" ||
           low == "usb composite device" ||
           low == "usb audio 2.0";
}

} // namespace

std::string Uac2Topology::summary() const {
    std::ostringstream oss;
    oss << "UAC2 Topology: AC_iface=" << static_cast<int>(ac_interface_num)
        << " ClockSource=" << static_cast<int>(clock_source_id)
        << " FeatureUnit=" << static_cast<int>(feature_unit_id)
        << " AS_iface=" << static_cast<int>(audio_streaming_iface)
        << " IAD_first=" << static_cast<int>(audio_iad_first_iface)
        << " Composite=" << (is_composite ? "yes" : "no")
        << " PlaybackAlts=" << playback_alts.size();

    for (const auto& alt : playback_alts) {
        oss << "\n  - iface=" << static_cast<int>(alt.interface_num)
            << " alt=" << static_cast<int>(alt.alt_setting)
            << " ch=" << static_cast<int>(alt.channels)
            << " bits=" << static_cast<int>(alt.bit_resolution)
            << "/" << (static_cast<int>(alt.subslot_size) * 8)
            << " ep_out=0x" << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<int>(alt.ep_out_addr) << std::dec
            << " max_pkt=" << alt.max_packet_size
            << " bInterval=" << static_cast<int>(alt.b_interval)
            << " sync=" << sync_type_name(alt.sync_type);
        if (alt.ep_fb_addr != 0) {
            oss << " ep_fb=0x" << std::hex << std::setw(2) << std::setfill('0')
                << static_cast<int>(alt.ep_fb_addr) << std::dec;
        }
    }
    return oss.str();
}

std::string Uac2DeviceRecord::display_name() const {
    const std::string prod = trim_ascii(product);
    const std::string mfg = trim_ascii(manufacturer);
    const std::string fr = trim_ascii(friendly_name);
    if (!prod.empty()) {
        if (!mfg.empty() && to_lower_ascii(prod).find(to_lower_ascii(mfg)) == std::string::npos &&
            mfg.size() <= 24) {
            return mfg + " " + prod;
        }
        return prod;
    }
    if (!fr.empty() && !is_generic_usb_name(fr)) {
        return fr;
    }
    if (!fr.empty()) {
        return fr + " (" + vid_pid_hex() + ")";
    }
    return "USB Audio DAC (" + vid_pid_hex() + ")";
}

std::string Uac2DeviceRecord::vid_pid_hex() const {
    std::ostringstream oss;
    oss << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << vid
        << ":" << std::setw(4) << std::setfill('0') << pid;
    return oss.str();
}

std::string Uac2DeviceRecord::interface_label() const {
    if (mi < 0) {
        return "Single";
    }
    std::ostringstream oss;
    oss << "MI_" << std::uppercase << std::hex << std::setw(2) << std::setfill('0') << (mi & 0xFF);
    return oss.str();
}

bool Uac2DeviceRecord::is_bound_ready() const {
    const std::string low = to_lower_ascii(trim_ascii(current_service));
    return low == "libusbk" || low == "winusb";
}

bool parse_uac2_config_descriptor(const uint8_t* data, size_t len, Uac2Topology& out, std::string& err) {
    out = Uac2Topology{};
    err.clear();

    if (data == nullptr || len < 9) {
        err = "Configuration descriptor buffer is null or shorter than 9 bytes.";
        return false;
    }

    const uint8_t cfg_len = data[0];
    const uint8_t cfg_type = data[1];
    if (cfg_len < 9 || cfg_type != 0x02u) {
        err = "Invalid USB configuration descriptor header.";
        return false;
    }

    const uint16_t total_len = read_le16(data + 2);
    if (total_len < 9 || static_cast<size_t>(total_len) > len) {
        err = "Configuration descriptor wTotalLength (" + std::to_string(total_len) +
              ") exceeds buffer length (" + std::to_string(len) + ") or is < 9.";
        return false;
    }

    enum class IfaceContext {
        None,
        AudioControl,
        AudioStreaming
    };

    IfaceContext ctx = IfaceContext::None;
    bool has_ac = false;
    bool has_cur_as = false;
    Uac2AltSetting cur_alt{};

    std::vector<uint8_t> clock_sources;
    std::vector<AcFeatureUnitInfo> feature_units;
    std::vector<AcInputTerminalInfo> input_terminals;
    std::vector<AcOutputTerminalInfo> output_terminals;
    std::set<uint8_t> non_audio_ifaces;
    std::set<uint8_t> audio_ifaces;
    int iad_count = 0;

    auto flush_cur_alt = [&]() {
        if (has_cur_as && cur_alt.ep_out_addr != 0) {
            out.playback_alts.push_back(cur_alt);
        }
        has_cur_as = false;
        cur_alt = Uac2AltSetting{};
    };

    size_t offset = 0;
    const size_t parse_end = static_cast<size_t>(total_len);
    while (offset < parse_end) {
        if (offset + 2 > parse_end) {
            err = "Truncated descriptor header at offset " + std::to_string(offset) + ".";
            return false;
        }

        const uint8_t bLength = data[offset];
        const uint8_t bType = data[offset + 1];
        if (bLength < 2) {
            err = "Malformed descriptor with bLength < 2 at offset " + std::to_string(offset) + ".";
            return false;
        }
        if (offset + bLength > parse_end) {
            err = "Truncated descriptor at offset " + std::to_string(offset) +
                  " (bLength=" + std::to_string(bLength) +
                  ", remaining=" + std::to_string(parse_end - offset) + ").";
            return false;
        }

        const uint8_t* desc = data + offset;

        switch (bType) {
            case 0x0Bu: { // Interface Association Descriptor (IAD)
                if (bLength < 8) {
                    err = "Malformed IAD descriptor (bLength < 8) at offset " + std::to_string(offset) + ".";
                    return false;
                }
                ++iad_count;
                const uint8_t first_iface = desc[2];
                const uint8_t fn_class = desc[4];
                if (fn_class == 0x01u && out.audio_iad_first_iface < 0) {
                    out.audio_iad_first_iface = static_cast<int16_t>(first_iface);
                }
                break;
            }
            case 0x04u: { // Standard Interface Descriptor
                if (bLength < 9) {
                    err = "Malformed Interface descriptor (bLength < 9) at offset " + std::to_string(offset) + ".";
                    return false;
                }
                flush_cur_alt();

                const uint8_t iface_num = desc[2];
                const uint8_t alt_num = desc[3];
                const uint8_t iface_class = desc[5];
                const uint8_t iface_subclass = desc[6];
                const uint8_t iface_proto = desc[7];

                if (iface_class == 0x01u) {
                    audio_ifaces.insert(iface_num);
                    // Strictly accept UAC2 (protocol 0x20) or audio interfaces when UAC2 descriptors are present.
                    if (iface_subclass == 0x01u && (iface_proto == 0x20u || iface_proto == 0x00u)) {
                        ctx = IfaceContext::AudioControl;
                        if (!has_ac) {
                            out.ac_interface_num = iface_num;
                            has_ac = true;
                        }
                    } else if (iface_subclass == 0x02u && (iface_proto == 0x20u || iface_proto == 0x00u)) {
                        ctx = IfaceContext::AudioStreaming;
                        has_cur_as = true;
                        cur_alt = Uac2AltSetting{};
                        cur_alt.interface_num = iface_num;
                        cur_alt.alt_setting = alt_num;
                    } else {
                        ctx = IfaceContext::None;
                    }
                } else {
                    non_audio_ifaces.insert(iface_num);
                    ctx = IfaceContext::None;
                }
                break;
            }
            case 0x24u: { // CS_INTERFACE
                if (bLength < 3) {
                    err = "Malformed CS_INTERFACE descriptor (bLength < 3) at offset " + std::to_string(offset) + ".";
                    return false;
                }
                const uint8_t subtype = desc[2];
                if (ctx == IfaceContext::AudioControl) {
                    if (subtype == 0x0Au) { // UAC2 CLOCK_SOURCE
                        if (bLength < 8) {
                            err = "Malformed UAC2 Clock Source descriptor at offset " + std::to_string(offset) + ".";
                            return false;
                        }
                        const uint8_t clock_id = desc[3];
                        clock_sources.push_back(clock_id);
                        if (out.clock_source_id == 0) {
                            out.clock_source_id = clock_id;
                        }
                    } else if (subtype == 0x06u) { // FEATURE_UNIT
                        if (bLength < 6) {
                            err = "Malformed UAC2 Feature Unit descriptor at offset " + std::to_string(offset) + ".";
                            return false;
                        }
                        AcFeatureUnitInfo fu;
                        fu.unit_id = desc[3];
                        fu.source_id = desc[4];
                        feature_units.push_back(fu);
                        if (out.feature_unit_id == 0) {
                            out.feature_unit_id = fu.unit_id;
                        }
                    } else if (subtype == 0x02u && bLength >= 17) { // UAC2 INPUT_TERMINAL
                        AcInputTerminalInfo it;
                        it.term_id = desc[3];
                        it.term_type = read_le16(desc + 4);
                        it.clock_source_id = desc[7];
                        input_terminals.push_back(it);
                    } else if (subtype == 0x03u && bLength >= 12) { // UAC2 OUTPUT_TERMINAL
                        AcOutputTerminalInfo ot;
                        ot.term_id = desc[3];
                        ot.term_type = read_le16(desc + 4);
                        ot.source_id = desc[7];
                        ot.clock_source_id = desc[8];
                        output_terminals.push_back(ot);
                    }
                } else if (ctx == IfaceContext::AudioStreaming && has_cur_as) {
                    if (subtype == 0x01u) { // AS_GENERAL
                        if (bLength >= 11) {
                            cur_alt.channels = desc[10];
                        }
                    } else if (subtype == 0x02u) { // FORMAT_TYPE
                        if (bLength >= 6 && desc[3] == 0x01u) {
                            cur_alt.subslot_size = desc[4];
                            cur_alt.bit_resolution = desc[5];
                        }
                    }
                }
                break;
            }
            case 0x05u: { // Standard Endpoint Descriptor
                if (bLength < 7) {
                    err = "Malformed Endpoint descriptor (bLength < 7) at offset " + std::to_string(offset) + ".";
                    return false;
                }
                if (ctx == IfaceContext::AudioStreaming && has_cur_as) {
                    const uint8_t ep_addr = desc[2];
                    const uint8_t bm_attr = desc[3];
                    const uint16_t max_pkt = read_le16(desc + 4);
                    const uint8_t b_interval = desc[6];

                    if ((bm_attr & 0x03u) == 0x01u) { // Isochronous
                        if ((ep_addr & 0x80u) == 0u) { // OUT
                            cur_alt.ep_out_addr = ep_addr;
                            cur_alt.max_packet_size = max_pkt;
                            cur_alt.b_interval = b_interval;
                            cur_alt.sync_type = decode_sync_type(bm_attr);
                        } else { // IN (Feedback)
                            cur_alt.ep_fb_addr = ep_addr;
                        }
                    }
                }
                break;
            }
            default:
                break;
        }

        offset += bLength;
    }

    flush_cur_alt();

    // Prefer the playback path's Feature Unit and Clock Source if Output/Input Terminals are present.
    for (const auto& ot : output_terminals) {
        if (ot.term_type >= 0x0300u && ot.term_type < 0x0400u) {
            if (ot.clock_source_id != 0) {
                out.clock_source_id = ot.clock_source_id;
            }
            for (const auto& fu : feature_units) {
                if (fu.unit_id == ot.source_id) {
                    out.feature_unit_id = fu.unit_id;
                    for (const auto& it : input_terminals) {
                        if (it.term_id == fu.source_id && it.clock_source_id != 0) {
                            out.clock_source_id = it.clock_source_id;
                            break;
                        }
                    }
                    break;
                }
            }
            break;
        }
    }

    if (out.playback_alts.empty()) {
        err = "No UAC2 playback isochronous OUT alternate settings found in configuration descriptor.";
        return false;
    }

    out.is_composite = (!non_audio_ifaces.empty() || iad_count > 1);
    out.audio_streaming_iface = out.playback_alts.front().interface_num;
    return true;
}

bool inspect_usb_device_descriptors(
    uint16_t vid,
    uint16_t pid,
    std::vector<uint8_t>& raw_cfg,
    Uac2Topology& out,
    std::string& err)
{
    raw_cfg.clear();
    out = Uac2Topology{};
    err.clear();

    bool found_device = false;
    bool parsed_ok = false;
    std::string last_fetch_err;
    std::string parse_err;

    std::string hub_err;
    if (!traverse_usb_hubs([&](HANDLE hub_h, ULONG port, const USB_NODE_CONNECTION_INFORMATION_EX& conn) -> bool {
            if (conn.DeviceDescriptor.idVendor != vid || conn.DeviceDescriptor.idProduct != pid) {
                return false;
            }
            found_device = true;
            const UCHAR num_cfgs = std::max<UCHAR>(1u, conn.DeviceDescriptor.bNumConfigurations);
            for (UCHAR cfg_idx = 0; cfg_idx < num_cfgs; ++cfg_idx) {
                std::string fetch_err;
                if (!fetch_config_descriptor_from_hub(hub_h, port, cfg_idx, raw_cfg, fetch_err)) {
                    last_fetch_err = fetch_err;
                    continue;
                }
                if (raw_cfg.size() >= 6 && conn.CurrentConfigurationValue != 0 &&
                    num_cfgs > 1 && raw_cfg[5] != conn.CurrentConfigurationValue) {
                    continue;
                }
                parsed_ok = parse_uac2_config_descriptor(raw_cfg.data(), raw_cfg.size(), out, parse_err);
                return true;
            }
            return true;
        }, hub_err)) {
        err = hub_err;
        return false;
    }

    if (parsed_ok) {
        return true;
    }
    if (found_device) {
        if (!parse_err.empty()) {
            err = parse_err;
        } else if (!last_fetch_err.empty()) {
            err = last_fetch_err;
        } else {
            err = "Found matching USB device, but could not retrieve its configuration descriptor.";
        }
        return false;
    }

    std::ostringstream oss;
    oss << "USB device VID_" << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << vid
        << "&PID_" << std::setw(4) << std::setfill('0') << pid
        << " not found on any USB hub (is it plugged in?).";
    err = oss.str();
    return false;
}

std::vector<Uac2DeviceRecord> discover_uac2_devices(std::string& err) {
    err.clear();
    std::vector<Uac2DeviceRecord> devices;
    const std::vector<SetupUsbNode> setup_nodes = enumerate_present_usb_nodes();

    std::string hub_err;
    if (!traverse_usb_hubs([&](HANDLE hub_h, ULONG port, const USB_NODE_CONNECTION_INFORMATION_EX& conn) -> bool {
            const uint16_t vid = conn.DeviceDescriptor.idVendor;
            const uint16_t pid = conn.DeviceDescriptor.idProduct;
            if (vid == 0 || pid == 0) {
                return false;
            }

            const UCHAR num_cfgs = std::max<UCHAR>(1u, conn.DeviceDescriptor.bNumConfigurations);
            std::vector<uint8_t> raw_cfg;
            Uac2Topology topo;
            bool is_uac2 = false;
            for (UCHAR cfg_idx = 0; cfg_idx < num_cfgs; ++cfg_idx) {
                std::string fetch_err;
                if (!fetch_config_descriptor_from_hub(hub_h, port, cfg_idx, raw_cfg, fetch_err)) {
                    continue;
                }
                if (raw_cfg.size() >= 6 && conn.CurrentConfigurationValue != 0 &&
                    num_cfgs > 1 && raw_cfg[5] != conn.CurrentConfigurationValue) {
                    continue;
                }
                std::string parse_err;
                if (parse_uac2_config_descriptor(raw_cfg.data(), raw_cfg.size(), topo, parse_err)) {
                    is_uac2 = true;
                    break;
                }
            }
            if (!is_uac2) {
                return false;
            }

            Uac2DeviceRecord rec;
            rec.vid = vid;
            rec.pid = pid;
            rec.is_high_speed = (conn.Speed >= UsbHighSpeed);
            rec.topology = std::move(topo);
            rec.manufacturer = fetch_string_descriptor_from_hub(hub_h, port, conn.DeviceDescriptor.iManufacturer);
            rec.product = fetch_string_descriptor_from_hub(hub_h, port, conn.DeviceDescriptor.iProduct);
            rec.serial = fetch_string_descriptor_from_hub(hub_h, port, conn.DeviceDescriptor.iSerialNumber);

            const std::wstring vp_w = format_vid_pid_w(vid, pid);
            const int16_t ac_iface = (rec.topology.audio_iad_first_iface >= 0)
                ? rec.topology.audio_iad_first_iface
                : static_cast<int16_t>(rec.topology.ac_interface_num);
            const std::wstring expected_mi_tag = vp_w + format_mi_suffix_w(ac_iface);
            const std::wstring serial_upper = to_upper_w(std::wstring(rec.serial.begin(), rec.serial.end()));

            // Collect matching SetupAPI nodes for this VID:PID (prefer exact serial match if multiple identical DACs exist)
            auto matches_vp = [&](const SetupUsbNode& n) {
                return n.instance_id_upper.find(vp_w) != std::wstring::npos;
            };

            const SetupUsbNode* exact_mi_node = nullptr;
            const SetupUsbNode* single_node = nullptr;
            const SetupUsbNode* fallback_audio_mi_node = nullptr;

            auto prefer_serial = [&](const SetupUsbNode* cur, const SetupUsbNode& cand) -> bool {
                if (cur == nullptr) {
                    return true;
                }
                if (!serial_upper.empty()) {
                    const bool cur_has = cur->instance_id_upper.find(serial_upper) != std::wstring::npos;
                    const bool cand_has = cand.instance_id_upper.find(serial_upper) != std::wstring::npos;
                    if (cand_has && !cur_has) {
                        return true;
                    }
                }
                return false;
            };

            for (const auto& node : setup_nodes) {
                if (!matches_vp(node)) {
                    continue;
                }
                if (node.instance_id_upper.find(expected_mi_tag) != std::wstring::npos) {
                    if (prefer_serial(exact_mi_node, node)) {
                        exact_mi_node = &node;
                    }
                } else if (node.parsed_mi < 0 && node.service_upper != "USBCCGP") {
                    if (prefer_serial(single_node, node)) {
                        single_node = &node;
                    }
                } else if (node.parsed_mi >= 0 &&
                           (node.service_upper == "USBAUDIO2" ||
                            node.service_upper == "LIBUSBK" ||
                            node.service_upper == "WINUSB")) {
                    if (prefer_serial(fallback_audio_mi_node, node)) {
                        fallback_audio_mi_node = &node;
                    }
                }
            }

            if (exact_mi_node != nullptr) {
                rec.mi = ac_iface;
                rec.instance_id = exact_mi_node->instance_id;
                rec.current_service = exact_mi_node->service;
                rec.driver_inf = exact_mi_node->driver_inf;
                rec.friendly_name = exact_mi_node->friendly_name;
            } else if (single_node != nullptr) {
                rec.mi = -1;
                rec.instance_id = single_node->instance_id;
                rec.current_service = single_node->service;
                rec.driver_inf = single_node->driver_inf;
                rec.friendly_name = single_node->friendly_name;
            } else if (fallback_audio_mi_node != nullptr) {
                rec.mi = fallback_audio_mi_node->parsed_mi;
                rec.instance_id = fallback_audio_mi_node->instance_id;
                rec.current_service = fallback_audio_mi_node->service;
                rec.driver_inf = fallback_audio_mi_node->driver_inf;
                rec.friendly_name = fallback_audio_mi_node->friendly_name;
            } else {
                rec.mi = rec.topology.is_composite ? ac_iface : -1;
            }

            devices.push_back(std::move(rec));
            return false; // keep scanning all ports/hubs
        }, hub_err)) {
        err = hub_err;
        return devices;
    }

    std::sort(devices.begin(), devices.end(), [](const Uac2DeviceRecord& a, const Uac2DeviceRecord& b) {
        return std::tie(a.vid, a.pid, a.mi, a.instance_id) <
               std::tie(b.vid, b.pid, b.mi, b.instance_id);
    });
    devices.erase(
        std::unique(devices.begin(), devices.end(), [](const Uac2DeviceRecord& a, const Uac2DeviceRecord& b) {
            return a.vid == b.vid && a.pid == b.pid && a.mi == b.mi && a.instance_id == b.instance_id;
        }),
        devices.end());

    return devices;
}

} // namespace echoa
