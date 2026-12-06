#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "tray_config.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>

namespace echoa {

namespace {

constexpr wchar_t kRunSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"AntiPopDacTray";
constexpr wchar_t kLegacyRunValueName[] = L"EchoAUac2Tray";
constexpr uint64_t kMaxLogBytes = 512ULL * 1024ULL;
constexpr size_t kMaxConfigBytes = 1024ULL * 1024ULL;

std::mutex& log_mutex() {
    static std::mutex m;
    return m;
}

std::string trim_ascii(const std::string& s) {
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

std::string to_lower_ascii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::string strip_quotes(std::string s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = s.substr(1, s.size() - 2);
    }
    return trim_ascii(s);
}

bool ensure_directory_recursive(const std::wstring& dir) {
    if (dir.empty()) {
        return false;
    }
    std::wstring clean = dir;
    while (clean.size() > 1 && (clean.back() == L'\\' || clean.back() == L'/')) {
        if (clean.size() == 3 && clean[1] == L':') {
            break;
        }
        clean.pop_back();
    }

    DWORD attrs = GetFileAttributesW(clean.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }

    size_t pos = clean.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 0) {
        std::wstring parent = clean.substr(0, pos);
        if (!(parent.size() == 2 && parent[1] == L':')) {
            ensure_directory_recursive(parent);
        }
    }

    if (CreateDirectoryW(clean.c_str(), nullptr)) {
        return true;
    }
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        attrs = GetFileAttributesW(clean.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    return false;
}

void ensure_parent_dir(const std::wstring& file_path) {
    size_t pos = file_path.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 0) {
        std::wstring parent = file_path.substr(0, pos);
        if (!(parent.size() == 2 && parent[1] == L':')) {
            ensure_directory_recursive(parent);
        }
    }
}

std::wstring get_env_var(const wchar_t* name) {
    DWORD len = GetEnvironmentVariableW(name, nullptr, 0);
    if (len == 0) {
        return {};
    }
    std::wstring buf(len, L'\0');
    DWORD written = GetEnvironmentVariableW(name, buf.data(), len);
    if (written == 0 || written >= len) {
        return {};
    }
    buf.resize(written);
    return buf;
}

std::wstring get_local_app_data_base() {
    std::wstring base = get_env_var(L"LOCALAPPDATA");
    if (base.empty()) {
        std::wstring profile = get_env_var(L"USERPROFILE");
        if (!profile.empty()) {
            base = profile + L"\\AppData\\Local";
        }
    }
    if (base.empty()) {
        base = L".";
    }
    while (base.size() > 1 && (base.back() == L'\\' || base.back() == L'/')) {
        base.pop_back();
    }
    return base;
}

bool parse_hex_u16_str(const std::string& raw, uint16_t& out) {
    std::string s = trim_ascii(raw);
    if (s.empty()) {
        return false;
    }
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s = s.substr(2);
    }
    if (s.empty()) {
        return false;
    }
    for (char ch : s) {
        if (!std::isxdigit(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    char* end = nullptr;
    unsigned long val = std::strtoul(s.c_str(), &end, 16);
    if (end == s.c_str() || *end != '\0' || val > 0xFFFFUL) {
        return false;
    }
    out = static_cast<uint16_t>(val);
    return true;
}

bool parse_mi_str(const std::string& raw, int16_t& out) {
    std::string s = to_lower_ascii(trim_ascii(raw));
    if (s.empty()) {
        return false;
    }
    if (s == "-1" || s == "single" || s == "auto" || s == "none") {
        out = -1;
        return true;
    }
    if (s.rfind("mi_", 0) == 0) {
        s = s.substr(3);
        uint16_t v = 0;
        if (parse_hex_u16_str(s, v) && v <= 255U) {
            out = static_cast<int16_t>(v);
            return true;
        }
        return false;
    }
    for (char ch : s) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    char* end = nullptr;
    long val = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0' || val < 0 || val > 255) {
        return false;
    }
    out = static_cast<int16_t>(val);
    return true;
}

bool parse_u32_str(const std::string& raw, uint32_t& out) {
    std::string s = trim_ascii(raw);
    if (s.empty()) {
        return false;
    }
    for (char ch : s) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    char* end = nullptr;
    unsigned long long val = std::strtoull(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0' || val > 0xFFFFFFFFULL) {
        return false;
    }
    out = static_cast<uint32_t>(val);
    return true;
}

bool parse_float_str(const std::string& raw, float& out) {
    std::string s = trim_ascii(raw);
    if (s.empty()) {
        return false;
    }
    char* end = nullptr;
    float val = std::strtof(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || !std::isfinite(val)) {
        return false;
    }
    out = val;
    return true;
}

bool parse_bool_str(const std::string& raw, bool& out) {
    std::string s = to_lower_ascii(trim_ascii(raw));
    if (s == "true" || s == "1" || s == "yes" || s == "on") {
        out = true;
        return true;
    }
    if (s == "false" || s == "0" || s == "no" || s == "off") {
        out = false;
        return true;
    }
    return false;
}

std::string format_win32_error(DWORD code) {
    wchar_t* msg_buf = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD len = FormatMessageW(flags, nullptr, code, 0, reinterpret_cast<LPWSTR>(&msg_buf), 0, nullptr);
    std::string result;
    if (len > 0 && msg_buf != nullptr) {
        result = trim_ascii(wide_to_utf8(std::wstring(msg_buf, len)));
        LocalFree(msg_buf);
    }
    if (result.empty()) {
        result = "Win32 error " + std::to_string(code);
    } else {
        result += " (error " + std::to_string(code) + ")";
    }
    return result;
}

bool write_all_bytes(HANDLE h, const char* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, 65536));
        DWORD written = 0;
        if (!WriteFile(h, data + offset, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
}

} // namespace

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

std::wstring get_app_data_dir() {
    std::wstring dir = get_local_app_data_base() + L"\\AntiPopDac";
    ensure_directory_recursive(dir);
    return dir;
}

std::wstring get_default_config_path() {
    return get_app_data_dir() + L"\\config.ini";
}

std::wstring get_default_log_path() {
    return get_app_data_dir() + L"\\antipop_dac_tray.log";
}

std::wstring get_tools_dir() {
    std::wstring dir = get_app_data_dir() + L"\\tools";
    ensure_directory_recursive(dir);
    return dir;
}

std::wstring get_legacy_config_path() {
    return get_local_app_data_base() + L"\\EchoAUac2\\config.ini";
}

bool migrate_legacy_config_if_needed(const std::wstring& new_cfg_path, const std::wstring& legacy_cfg_path) {
    if (new_cfg_path.empty() || legacy_cfg_path.empty()) {
        return false;
    }
    if (GetFileAttributesW(new_cfg_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    if (GetFileAttributesW(legacy_cfg_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }

    TrayConfig cfg;
    if (!load_tray_config(legacy_cfg_path, cfg)) {
        return false;
    }
    cfg.auto_select_dac = true;
    if (cfg.vid != 0 && cfg.pid != 0) {
        if (cfg.vid == 0x3302 && cfg.pid == 0x12C5 && cfg.mi < 0) {
            cfg.mi = 0;
        }
        bool has_profile = false;
        for (const auto& p : cfg.profiles) {
            if (p.vid == cfg.vid && p.pid == cfg.pid) {
                has_profile = true;
                break;
            }
        }
        if (!has_profile) {
            DacProfile dp;
            dp.vid = cfg.vid;
            dp.pid = cfg.pid;
            dp.mi = cfg.mi;
            dp.enabled = true;
            dp.name = (cfg.vid == 0x3302 && cfg.pid == 0x12C5) ? "Moondrop Echo-A" : "Migrated USB DAC";
            cfg.profiles.push_back(std::move(dp));
        }
    }
    return save_tray_config(new_cfg_path, cfg);
}

bool load_tray_config(const std::wstring& path, TrayConfig& cfg) {
    cfg = TrayConfig{};
    if (path.empty()) {
        return false;
    }

    HANDLE h = CreateFileW(path.c_str(),
                           GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER file_size{};
    if (!GetFileSizeEx(h, &file_size) || file_size.QuadPart < 0) {
        CloseHandle(h);
        return false;
    }

    const size_t to_read = static_cast<size_t>(
        std::min<uint64_t>(static_cast<uint64_t>(file_size.QuadPart), kMaxConfigBytes));
    std::string contents(to_read, '\0');
    size_t total_read = 0;
    while (total_read < to_read) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(to_read - total_read, 65536));
        DWORD nread = 0;
        if (!ReadFile(h, contents.data() + total_read, chunk, &nread, nullptr)) {
            CloseHandle(h);
            return false;
        }
        if (nread == 0) {
            break;
        }
        total_read += nread;
    }
    CloseHandle(h);
    contents.resize(total_read);

    // Strip UTF-8 BOM if present
    if (contents.size() >= 3 &&
        static_cast<unsigned char>(contents[0]) == 0xEF &&
        static_cast<unsigned char>(contents[1]) == 0xBB &&
        static_cast<unsigned char>(contents[2]) == 0xBF) {
        contents.erase(0, 3);
    }

    bool in_dac_section = false;
    DacProfile cur_dac{};
    auto flush_dac = [&]() {
        if (in_dac_section && cur_dac.vid != 0 && cur_dac.pid != 0) {
            bool dup = false;
            for (const auto& ex : cfg.profiles) {
                if (ex.vid == cur_dac.vid && ex.pid == cur_dac.pid && ex.mi == cur_dac.mi) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                cfg.profiles.push_back(cur_dac);
            }
        }
        in_dac_section = false;
        cur_dac = DacProfile{};
    };

    std::istringstream iss(contents);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::string trimmed = trim_ascii(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
            continue;
        }
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            flush_dac();
            std::string sec = to_lower_ascii(trim_ascii(trimmed.substr(1, trimmed.size() - 2)));
            if (sec.rfind("dac.", 0) == 0) {
                in_dac_section = true;
                cur_dac = DacProfile{};
            }
            continue;
        }

        size_t eq = trimmed.find('=');
        if (eq == std::string::npos) {
            continue;
        }

        std::string key = to_lower_ascii(trim_ascii(trimmed.substr(0, eq)));
        std::string val = trim_ascii(trimmed.substr(eq + 1));

        if (in_dac_section) {
            if (key == "name") {
                cur_dac.name = strip_quotes(val);
            } else if (key == "vid") {
                uint16_t v = 0;
                if (parse_hex_u16_str(val, v) && v != 0) {
                    cur_dac.vid = v;
                }
            } else if (key == "pid") {
                uint16_t v = 0;
                if (parse_hex_u16_str(val, v) && v != 0) {
                    cur_dac.pid = v;
                }
            } else if (key == "mi") {
                int16_t m = -1;
                if (parse_mi_str(val, m)) {
                    cur_dac.mi = m;
                }
            } else if (key == "enabled") {
                bool b = true;
                if (parse_bool_str(val, b)) {
                    cur_dac.enabled = b;
                }
            }
            continue;
        }

        if (key == "vid") {
            uint16_t v = 0;
            if (parse_hex_u16_str(val, v) && v != 0) {
                cfg.vid = v;
            }
        } else if (key == "pid") {
            uint16_t v = 0;
            if (parse_hex_u16_str(val, v) && v != 0) {
                cfg.pid = v;
            }
        } else if (key == "mi") {
            int16_t m = -1;
            if (parse_mi_str(val, m)) {
                cfg.mi = m;
            }
        } else if (key == "auto_select_dac") {
            bool b = true;
            if (parse_bool_str(val, b)) {
                cfg.auto_select_dac = b;
            }
        } else if (key == "rate") {
            uint32_t v = 0;
            if (parse_u32_str(val, v) && v <= 768000U) {
                cfg.rate = v;
            }
        } else if (key == "buffer_ms") {
            uint32_t v = 0;
            if (parse_u32_str(val, v) && v >= 1U && v <= 500U) {
                cfg.buffer_ms = v;
            }
        } else if (key == "urb_ms") {
            uint32_t v = 0;
            if (parse_u32_str(val, v) && v >= 1U && v <= 50U) {
                cfg.urb_ms = v;
            }
        } else if (key == "volume_db") {
            float v = 0.0f;
            if (parse_float_str(val, v) && v >= -120.0f && v <= 24.0f) {
                cfg.volume_db = v;
            }
        } else if (key == "volume_sync") {
            bool b = true;
            if (parse_bool_str(val, b)) {
                cfg.volume_sync = b;
            }
        } else if (key == "adaptive_buffer") {
            bool b = true;
            if (parse_bool_str(val, b)) {
                cfg.adaptive_buffer = b;
            }
        } else if (key == "input") {
            std::string cleaned = strip_quotes(val);
            if (!cleaned.empty()) {
                cfg.input = cleaned;
            }
        }
    }

    flush_dac();
    return true;
}

bool save_tray_config(const std::wstring& path, const TrayConfig& cfg) {
    if (path.empty()) {
        return false;
    }
    ensure_parent_dir(path);

    std::ostringstream oss;
    oss << "[general]\r\n"
        << "vid=" << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << cfg.vid << "\r\n"
        << "pid=" << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << cfg.pid << "\r\n"
        << std::dec
        << "mi=" << cfg.mi << "\r\n"
        << "auto_select_dac=" << (cfg.auto_select_dac ? "true" : "false") << "\r\n"
        << "rate=" << cfg.rate << "\r\n"
        << "buffer_ms=" << cfg.buffer_ms << "\r\n"
        << "urb_ms=" << cfg.urb_ms << "\r\n"
        << "volume_db=" << std::fixed << std::setprecision(2) << cfg.volume_db << "\r\n"
        << "volume_sync=" << (cfg.volume_sync ? "true" : "false") << "\r\n"
        << "adaptive_buffer=" << (cfg.adaptive_buffer ? "true" : "false") << "\r\n"
        << "input=" << cfg.input << "\r\n";

    size_t dac_idx = 0;
    for (const auto& p : cfg.profiles) {
        if (p.vid == 0 || p.pid == 0) {
            continue;
        }
        oss << "\r\n[dac." << dac_idx++ << "]\r\n"
            << "name=" << p.name << "\r\n"
            << "vid=" << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << p.vid << "\r\n"
            << "pid=" << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << p.pid << "\r\n"
            << std::dec
            << "mi=" << p.mi << "\r\n"
            << "enabled=" << (p.enabled ? "true" : "false") << "\r\n";
    }

    const std::string data = oss.str();

    const std::wstring tmp_path = path + L".tmp";
    HANDLE h = CreateFileW(tmp_path.c_str(),
                           GENERIC_WRITE,
                           0,
                           nullptr,
                           CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        bool ok = write_all_bytes(h, data.data(), data.size());
        if (ok) {
            FlushFileBuffers(h);
        }
        CloseHandle(h);
        if (ok && MoveFileExW(tmp_path.c_str(), path.c_str(),
                              MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        DeleteFileW(tmp_path.c_str());
    }

    h = CreateFileW(path.c_str(),
                    GENERIC_WRITE,
                    0,
                    nullptr,
                    CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool ok = write_all_bytes(h, data.data(), data.size());
    CloseHandle(h);
    return ok;
}

bool is_startup_enabled() {
    HKEY hKey = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, KEY_QUERY_VALUE, &hKey);
    if (rc != ERROR_SUCCESS) {
        return false;
    }

    DWORD type = 0;
    DWORD bytes = 0;
    rc = RegQueryValueExW(hKey, kRunValueName, nullptr, &type, nullptr, &bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes <= sizeof(wchar_t)) {
        RegCloseKey(hKey);
        return false;
    }

    std::wstring buf(bytes / sizeof(wchar_t) + 1, L'\0');
    DWORD read_bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    rc = RegQueryValueExW(hKey, kRunValueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &read_bytes);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS) {
        return false;
    }

    for (wchar_t wc : buf) {
        if (wc == L'\0') {
            break;
        }
        if (wc != L' ' && wc != L'\t') {
            return true;
        }
    }
    return false;
}

bool set_startup_enabled(bool enable, const std::wstring& exe_path, std::string& err) {
    err.clear();
    if (enable) {
        if (exe_path.empty()) {
            err = "Executable path is empty.";
            return false;
        }
        HKEY hKey = nullptr;
        LONG rc = RegCreateKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, nullptr,
                                  REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
        if (rc != ERROR_SUCCESS) {
            err = "RegCreateKeyExW failed: " + format_win32_error(static_cast<DWORD>(rc));
            return false;
        }

        std::wstring value = exe_path;
        if (!(value.size() >= 2 && value.front() == L'"' && value.back() == L'"')) {
            value = L"\"" + exe_path + L"\"";
        }
        const DWORD byte_len = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
        rc = RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(value.c_str()), byte_len);
        RegDeleteValueW(hKey, kLegacyRunValueName);
        RegCloseKey(hKey);
        if (rc != ERROR_SUCCESS) {
            err = "RegSetValueExW failed: " + format_win32_error(static_cast<DWORD>(rc));
            return false;
        }
        return true;
    }

    HKEY hKey = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, KEY_SET_VALUE, &hKey);
    if (rc == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (rc != ERROR_SUCCESS) {
        err = "RegOpenKeyExW failed: " + format_win32_error(static_cast<DWORD>(rc));
        return false;
    }
    rc = RegDeleteValueW(hKey, kRunValueName);
    RegDeleteValueW(hKey, kLegacyRunValueName);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
        err = "RegDeleteValueW failed: " + format_win32_error(static_cast<DWORD>(rc));
        return false;
    }
    return true;
}

void append_tray_log(const std::wstring& path, const std::string& line) {
    if (path.empty()) {
        return;
    }

    std::lock_guard<std::mutex> lock(log_mutex());
    ensure_parent_dir(path);

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        uint64_t sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                      static_cast<uint64_t>(fad.nFileSizeLow);
        if (sz >= kMaxLogBytes) {
            std::wstring rotated = path + L".1";
            MoveFileExW(path.c_str(), rotated.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    HANDLE h = CreateFileW(path.c_str(),
                           FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr,
                           OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);

    std::string clean_line = line;
    while (!clean_line.empty() && (clean_line.back() == '\r' || clean_line.back() == '\n')) {
        clean_line.pop_back();
    }

    char prefix[40];
    std::snprintf(prefix, sizeof(prefix), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    std::string entry = std::string(prefix) + clean_line + "\r\n";
    write_all_bytes(h, entry.data(), entry.size());
    CloseHandle(h);
}

} // namespace echoa
