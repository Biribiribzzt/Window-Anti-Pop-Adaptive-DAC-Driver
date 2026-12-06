#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "tray_config.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>

namespace {

bool check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] Line " << line << ": " << expr << "\n";
        return false;
    }
    return true;
}

#define EXPECT(expr)                         \
    do {                                     \
        if (!check((expr), #expr, __LINE__)) \
            return false;                    \
    } while (0)

std::wstring make_temp_path(const wchar_t* name) {
    wchar_t tmp_dir[MAX_PATH]{};
    DWORD len = GetTempPathW(MAX_PATH, tmp_dir);
    if (len == 0 || len >= MAX_PATH) {
        return std::wstring(name);
    }
    return std::wstring(tmp_dir) + L"antipop_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" + name;
}

bool write_raw_file(const std::wstring& path, const std::string& content) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);
    return ok && written == content.size();
}

bool test_missing_file_defaults() {
    std::cout << "[test] Missing INI defaults...\n";
    const std::wstring missing = make_temp_path(L"nonexistent_config.ini");
    DeleteFileW(missing.c_str());

    echoa::TrayConfig cfg;
    cfg.vid = 0x1234;
    cfg.rate = 96000;
    cfg.buffer_ms = 32;
    cfg.volume_sync = false;

    bool loaded = echoa::load_tray_config(missing, cfg);
    EXPECT(!loaded);
    EXPECT(cfg.vid == 0);
    EXPECT(cfg.pid == 0);
    EXPECT(cfg.mi == -1);
    EXPECT(cfg.auto_select_dac == true);
    EXPECT(cfg.rate == 0);
    EXPECT(cfg.buffer_ms == 16);
    EXPECT(cfg.urb_ms == 2);
    EXPECT(std::fabs(cfg.volume_db - 0.0f) < 1e-6f);
    EXPECT(cfg.volume_sync == true);
    EXPECT(cfg.adaptive_buffer == true);
    EXPECT(cfg.input == "CABLE Output");
    EXPECT(cfg.profiles.empty());
    return true;
}

bool test_round_trip_and_multi_dac() {
    std::cout << "[test] INI save/load round-trip (Auto=0 + multi-DAC profiles)...\n";
    const std::wstring path = make_temp_path(L"roundtrip.ini");
    DeleteFileW(path.c_str());

    echoa::TrayConfig out;
    out.vid = 0x1234;
    out.pid = 0xABCD;
    out.mi = 2;
    out.auto_select_dac = false;
    out.rate = 0; // Auto match Windows
    out.buffer_ms = 24;
    out.urb_ms = 4;
    out.volume_db = -3.5f;
    out.volume_sync = false;
    out.adaptive_buffer = false;
    out.input = "Hi-Fi Cable Output";

    echoa::DacProfile p0;
    p0.name = "Moondrop Echo-A";
    p0.vid = 0x3302;
    p0.pid = 0x12C5;
    p0.mi = 0;
    p0.enabled = true;

    echoa::DacProfile p1;
    p1.name = "Desk DAC";
    p1.vid = 0x20B1;
    p1.pid = 0x3008;
    p1.mi = -1;
    p1.enabled = false;

    out.profiles = {p0, p1};

    EXPECT(echoa::save_tray_config(path, out));

    echoa::TrayConfig in;
    EXPECT(echoa::load_tray_config(path, in));
    EXPECT(in.vid == 0x1234);
    EXPECT(in.pid == 0xABCD);
    EXPECT(in.mi == 2);
    EXPECT(in.auto_select_dac == false);
    EXPECT(in.rate == 0);
    EXPECT(in.buffer_ms == 24);
    EXPECT(in.urb_ms == 4);
    EXPECT(std::fabs(in.volume_db - (-3.5f)) < 0.01f);
    EXPECT(in.volume_sync == false);
    EXPECT(in.adaptive_buffer == false);
    EXPECT(in.input == "Hi-Fi Cable Output");
    EXPECT(in.profiles.size() == 2);
    if (in.profiles.size() == 2) {
        EXPECT(in.profiles[0].name == "Moondrop Echo-A");
        EXPECT(in.profiles[0].vid == 0x3302);
        EXPECT(in.profiles[0].pid == 0x12C5);
        EXPECT(in.profiles[0].mi == 0);
        EXPECT(in.profiles[0].enabled == true);

        EXPECT(in.profiles[1].name == "Desk DAC");
        EXPECT(in.profiles[1].vid == 0x20B1);
        EXPECT(in.profiles[1].pid == 0x3008);
        EXPECT(in.profiles[1].mi == -1);
        EXPECT(in.profiles[1].enabled == false);
    }

    DeleteFileW(path.c_str());
    return true;
}

bool test_legacy_migration() {
    std::cout << "[test] Legacy EchoAUac2 -> AntiPopDac config migration...\n";
    const std::wstring legacy = make_temp_path(L"legacy_echoa.ini");
    const std::wstring migrated = make_temp_path(L"new_antipop.ini");
    DeleteFileW(legacy.c_str());
    DeleteFileW(migrated.c_str());

    const std::string legacy_ini =
        "[echoa]\r\n"
        "vid=3302\r\n"
        "pid=12C5\r\n"
        "rate=96000\r\n"
        "buffer_ms=16\r\n"
        "urb_ms=2\r\n"
        "volume_sync=true\r\n"
        "adaptive_buffer=true\r\n"
        "input=Hi-Fi Cable Output\r\n";
    EXPECT(write_raw_file(legacy, legacy_ini));

    EXPECT(echoa::migrate_legacy_config_if_needed(migrated, legacy));
    // Second run must be a no-op since destination exists
    EXPECT(!echoa::migrate_legacy_config_if_needed(migrated, legacy));

    echoa::TrayConfig cfg;
    EXPECT(echoa::load_tray_config(migrated, cfg));
    EXPECT(cfg.vid == 0x3302);
    EXPECT(cfg.pid == 0x12C5);
    EXPECT(cfg.mi == 0);
    EXPECT(cfg.auto_select_dac == true);
    EXPECT(cfg.rate == 96000);
    EXPECT(cfg.input == "Hi-Fi Cable Output");
    EXPECT(cfg.profiles.size() == 1);
    if (!cfg.profiles.empty()) {
        EXPECT(cfg.profiles[0].name == "Moondrop Echo-A");
        EXPECT(cfg.profiles[0].mi == 0);
    }

    DeleteFileW(legacy.c_str());
    DeleteFileW(migrated.c_str());
    return true;
}

bool test_malformed_ini() {
    std::cout << "[test] Malformed INI graceful handling...\n";
    const std::wstring path = make_temp_path(L"malformed.ini");

    const std::string bad_ini =
        "\xEF\xBB\xBF"
        "# comment line\n"
        "; another comment\n"
        "this_line_has_no_equals\n"
        "[echoa]\n"
        "vid = not_hex\n"
        "pid = 0x12C5\n"
        "mi = invalid\n"
        "rate = -48000\n"
        "buffer_ms = 0\n"
        "urb_ms = abc\n"
        "volume_db = NaN\n"
        "volume_sync = maybe\n"
        "input = \"CABLE Output\"\n"
        "unknown_key = 42\n";

    EXPECT(write_raw_file(path, bad_ini));

    echoa::TrayConfig cfg;
    EXPECT(echoa::load_tray_config(path, cfg));
    EXPECT(cfg.vid == 0);
    EXPECT(cfg.pid == 0x12C5);
    EXPECT(cfg.mi == -1);
    EXPECT(cfg.rate == 0);
    EXPECT(cfg.buffer_ms == 16);
    EXPECT(cfg.urb_ms == 2);
    EXPECT(std::fabs(cfg.volume_db - 0.0f) < 1e-6f);
    EXPECT(cfg.volume_sync == true);
    EXPECT(cfg.input == "CABLE Output");

    DeleteFileW(path.c_str());
    return true;
}

bool test_app_paths_and_log() {
    std::cout << "[test] AppData paths and rolling logger...\n";
    std::wstring dir = echoa::get_app_data_dir();
    std::wstring cfg_path = echoa::get_default_config_path();
    std::wstring log_path = echoa::get_default_log_path();
    std::wstring tools_dir = echoa::get_tools_dir();

    EXPECT(!dir.empty());
    EXPECT(dir.find(L"AntiPopDac") != std::wstring::npos);
    EXPECT(cfg_path.find(L"config.ini") != std::wstring::npos);
    EXPECT(log_path.find(L"antipop_dac_tray.log") != std::wstring::npos);
    EXPECT(tools_dir.find(L"tools") != std::wstring::npos);

    const std::wstring test_log = make_temp_path(L"tray_test.log");
    DeleteFileW(test_log.c_str());
    DeleteFileW((test_log + L".1").c_str());

    echoa::append_tray_log(test_log, "unit test log line 1");
    echoa::append_tray_log(test_log, "unit test log line 2\n");

    DWORD attrs = GetFileAttributesW(test_log.c_str());
    EXPECT(attrs != INVALID_FILE_ATTRIBUTES);

    DeleteFileW(test_log.c_str());
    DeleteFileW((test_log + L".1").c_str());
    return true;
}

bool test_startup_read_smoke() {
    std::cout << "[test] is_startup_enabled() read-only smoke test...\n";
    bool enabled = echoa::is_startup_enabled();
    std::cout << "  HKCU Run\\AntiPopDacTray currently: " << (enabled ? "enabled" : "disabled") << "\n";
    return true;
}

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);

    if (!test_missing_file_defaults()) return 1;
    if (!test_round_trip_and_multi_dac()) return 1;
    if (!test_legacy_migration()) return 1;
    if (!test_malformed_ini()) return 1;
    if (!test_app_paths_and_log()) return 1;
    if (!test_startup_read_smoke()) return 1;

    std::cout << "[PASS] All tray_config unit tests passed.\n";
    return 0;
}
