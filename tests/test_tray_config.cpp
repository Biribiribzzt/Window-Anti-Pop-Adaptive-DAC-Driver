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
    return std::wstring(tmp_dir) + L"echoa_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" + name;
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
    cfg.rate = 96000;
    cfg.buffer_ms = 32;
    cfg.volume_sync = false;

    bool loaded = echoa::load_tray_config(missing, cfg);
    EXPECT(!loaded);
    EXPECT(cfg.vid == 0x3302);
    EXPECT(cfg.pid == 0x12C5);
    EXPECT(cfg.rate == 0);
    EXPECT(cfg.buffer_ms == 16);
    EXPECT(cfg.urb_ms == 2);
    EXPECT(std::fabs(cfg.volume_db - 0.0f) < 1e-6f);
    EXPECT(cfg.volume_sync == true);
    EXPECT(cfg.adaptive_buffer == true);
    EXPECT(cfg.input == "CABLE Output");
    return true;
}

bool test_round_trip() {
    std::cout << "[test] INI save/load round-trip (including Auto=0 rate)...\n";
    const std::wstring path = make_temp_path(L"roundtrip.ini");
    DeleteFileW(path.c_str());

    echoa::TrayConfig out;
    out.vid = 0x1234;
    out.pid = 0xABCD;
    out.rate = 0; // Auto match Windows
    out.buffer_ms = 24;
    out.urb_ms = 4;
    out.volume_db = -3.5f;
    out.volume_sync = false;
    out.adaptive_buffer = false;
    out.input = "VoiceMeeter Output";

    EXPECT(echoa::save_tray_config(path, out));

    echoa::TrayConfig in;
    EXPECT(echoa::load_tray_config(path, in));
    EXPECT(in.vid == 0x1234);
    EXPECT(in.pid == 0xABCD);
    EXPECT(in.rate == 0);
    EXPECT(in.buffer_ms == 24);
    EXPECT(in.urb_ms == 4);
    EXPECT(std::fabs(in.volume_db - (-3.5f)) < 0.01f);
    EXPECT(in.volume_sync == false);
    EXPECT(in.adaptive_buffer == false);
    EXPECT(in.input == "VoiceMeeter Output");

    // Also test non-zero rate round-trip
    out.rate = 192000;
    out.volume_sync = true;
    out.adaptive_buffer = true;
    EXPECT(echoa::save_tray_config(path, out));
    EXPECT(echoa::load_tray_config(path, in));
    EXPECT(in.rate == 192000);
    EXPECT(in.volume_sync == true);
    EXPECT(in.adaptive_buffer == true);

    DeleteFileW(path.c_str());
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
    EXPECT(cfg.vid == 0x3302);       // invalid -> kept default
    EXPECT(cfg.pid == 0x12C5);       // valid 0x-prefixed hex
    EXPECT(cfg.rate == 0);           // negative -> kept default
    EXPECT(cfg.buffer_ms == 16);     // 0 invalid -> kept default
    EXPECT(cfg.urb_ms == 2);         // non-numeric -> kept default
    EXPECT(std::fabs(cfg.volume_db - 0.0f) < 1e-6f); // NaN -> kept default
    EXPECT(cfg.volume_sync == true); // "maybe" -> kept default
    EXPECT(cfg.input == "CABLE Output");

    // Partial valid overrides alongside garbage
    const std::string partial_ini =
        "rate = 96000\n"
        "buffer_ms = 8\n"
        "volume_sync = 0\n"
        "vid = ZZZZ\n";
    EXPECT(write_raw_file(path, partial_ini));
    EXPECT(echoa::load_tray_config(path, cfg));
    EXPECT(cfg.vid == 0x3302);
    EXPECT(cfg.rate == 96000);
    EXPECT(cfg.buffer_ms == 8);
    EXPECT(cfg.volume_sync == false);

    DeleteFileW(path.c_str());
    return true;
}

bool test_app_paths_and_log() {
    std::cout << "[test] AppData paths and rolling logger...\n";
    std::wstring dir = echoa::get_app_data_dir();
    std::wstring cfg_path = echoa::get_default_config_path();
    std::wstring log_path = echoa::get_default_log_path();

    EXPECT(!dir.empty());
    EXPECT(cfg_path.find(L"config.ini") != std::wstring::npos);
    EXPECT(log_path.find(L"echoa_tray.log") != std::wstring::npos);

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
    std::cout << "  HKCU Run\\EchoAUac2Tray currently: " << (enabled ? "enabled" : "disabled") << "\n";
    return true;
}

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);

    if (!test_missing_file_defaults()) return 1;
    if (!test_round_trip()) return 1;
    if (!test_malformed_ini()) return 1;
    if (!test_app_paths_and_log()) return 1;
    if (!test_startup_read_smoke()) return 1;

    std::cout << "[PASS] All tray_config unit tests passed.\n";
    return 0;
}
