#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>

#include "driver_manager.hpp"
#include "tray_config.hpp"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace echoa {

namespace {

constexpr wchar_t kZadigUrl[] =
    L"https://github.com/pbatard/libwdi/releases/download/v1.5.1/zadig-2.9.exe";

bool file_exists_regular(const std::wstring& path) {
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring get_current_exe_path_local() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() >= 32768) {
            return {};
        }
        buf.resize(buf.size() * 2);
    }
}

std::wstring get_exe_dir_local() {
    std::wstring exe = get_current_exe_path_local();
    size_t pos = exe.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return L".";
    }
    return exe.substr(0, pos);
}

std::string format_win32_err(DWORD code) {
    wchar_t* msg_buf = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        code,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msg_buf),
        0,
        nullptr);
    std::string out;
    if (len > 0 && msg_buf != nullptr) {
        out = wide_to_utf8(std::wstring(msg_buf, len));
        LocalFree(msg_buf);
        while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' ')) {
            out.pop_back();
        }
    }
    if (out.empty()) {
        out = "Win32 error " + std::to_string(code);
    }
    return out;
}

std::string sanitize_device_label(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (std::isalnum(ch) || ch == ' ' || ch == '-' || ch == '_' || ch == '(' || ch == ')') {
            out.push_back(static_cast<char>(ch));
        }
    }
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.empty()) {
        return "USB Audio DAC";
    }
    if (out.size() > 64) {
        out.resize(64);
    }
    return out;
}

bool is_safe_oem_inf(const std::wstring& inf) {
    if (inf.size() < 8 || inf.size() > 64) {
        return false;
    }
    std::wstring lower = inf;
    for (wchar_t& wc : lower) {
        wc = static_cast<wchar_t>(std::towlower(wc));
        if (wc == L'\\' || wc == L'/' || wc == L' ' || wc == L'"' || wc == L';') {
            return false;
        }
    }
    if (lower.rfind(L"oem", 0) != 0) {
        return false;
    }
    if (lower.size() < 4 || lower.substr(lower.size() - 4) != L".inf") {
        return false;
    }
    for (size_t i = 3; i + 4 < lower.size(); ++i) {
        if (!std::iswdigit(lower[i])) {
            return false;
        }
    }
    return true;
}

void delete_dir_tree_best_effort(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
                continue;
            }
            std::wstring full = dir + L"\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                delete_dir_tree_best_effort(full);
            } else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    RemoveDirectoryW(dir.c_str());
}

bool run_command_captured(const std::wstring& cmd_line, DWORD& exit_code, std::string& output, std::string& err) {
    exit_code = 1;
    output.clear();
    err.clear();

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        err = "CreatePipe failed: " + format_win32_err(GetLastError());
        return false;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;

    PROCESS_INFORMATION pi{};
    std::wstring mutable_cmd = cmd_line;
    BOOL ok = CreateProcessW(
        nullptr,
        mutable_cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    CloseHandle(write_pipe);

    if (!ok) {
        DWORD gle = GetLastError();
        CloseHandle(read_pipe);
        err = "CreateProcessW failed: " + format_win32_err(gle);
        return false;
    }

    char buf[4096];
    DWORD nread = 0;
    while (ReadFile(read_pipe, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
        output.append(buf, nread);
    }
    CloseHandle(read_pipe);

    WaitForSingleObject(pi.hProcess, 60000);
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}

bool read_utf8_file(const std::wstring& path, std::string& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    char buf[4096];
    DWORD nread = 0;
    while (ReadFile(h, buf, sizeof(buf), &nread, nullptr) && nread > 0) {
        out.append(buf, nread);
    }
    CloseHandle(h);
    return true;
}

} // namespace

std::wstring find_wdi_simple_path() {
    const std::wstring exe_dir = get_exe_dir_local();
    const std::vector<std::wstring> candidates = {
        exe_dir + L"\\wdi-simple.exe",
        exe_dir + L"\\tools\\wdi-simple.exe",
        get_tools_dir() + L"\\wdi-simple.exe"
    };
    for (const auto& c : candidates) {
        if (file_exists_regular(c)) {
            return c;
        }
    }
    return {};
}

BindOutcome bind_dac_libusbk(const Uac2DeviceRecord& dev, std::string& details, std::string& err) {
    details.clear();
    err.clear();

    if (dev.vid == 0 || dev.pid == 0 || dev.topology.playback_alts.empty()) {
        err = "Selected device is not a valid UAC2 playback device.";
        return BindOutcome::Failed;
    }

    const std::wstring wdi_exe = find_wdi_simple_path();
    if (wdi_exe.empty()) {
        err = "wdi-simple.exe was not found next to the configurator or in %LOCALAPPDATA%\\AntiPopDac\\tools.";
        details = err;
        return BindOutcome::HelperMissing;
    }

    wchar_t tmp_dir[MAX_PATH]{};
    DWORD tmp_len = GetTempPathW(MAX_PATH, tmp_dir);
    if (tmp_len == 0 || tmp_len >= MAX_PATH) {
        err = "GetTempPathW failed.";
        return BindOutcome::Failed;
    }
    std::wstring extract_dir = std::wstring(tmp_dir) + L"AntiPopDacWdi_" +
                               std::to_wstring(GetCurrentProcessId()) + L"_" +
                               std::to_wstring(GetTickCount());
    CreateDirectoryW(extract_dir.c_str(), nullptr);

    const std::string safe_name = sanitize_device_label(dev.display_name());
    std::ostringstream args;
    args << "-t 2"
         << " -v 0x" << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << dev.vid
         << " -p 0x" << std::setw(4) << std::setfill('0') << dev.pid << std::dec;
    if (dev.mi >= 0) {
        args << " -i " << static_cast<int>(dev.mi);
    }
    args << " -n \"" << safe_name << "\""
         << " -f \"antipop_" << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << dev.vid
         << "_" << std::setw(4) << std::setfill('0') << dev.pid << std::dec << ".inf\""
         << " -d \"" << wide_to_utf8(extract_dir) << "\"";

    const std::wstring args_w = utf8_to_wide(args.str());
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = wdi_exe.c_str();
    sei.lpParameters = args_w.c_str();
    sei.lpDirectory = extract_dir.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        DWORD gle = GetLastError();
        delete_dir_tree_best_effort(extract_dir);
        if (gle == ERROR_CANCELLED) {
            err = "Administrator elevation was cancelled by the user.";
            return BindOutcome::UserCancelled;
        }
        err = "Failed to launch wdi-simple.exe elevated: " + format_win32_err(gle);
        return BindOutcome::Failed;
    }

    DWORD wait_res = WAIT_OBJECT_0;
    DWORD exit_code = 1;
    if (sei.hProcess != nullptr) {
        wait_res = WaitForSingleObject(sei.hProcess, 120000);
        if (wait_res == WAIT_OBJECT_0) {
            GetExitCodeProcess(sei.hProcess, &exit_code);
        }
        CloseHandle(sei.hProcess);
    }

    delete_dir_tree_best_effort(extract_dir);

    if (wait_res != WAIT_OBJECT_0) {
        err = "Timed out waiting for libusbK driver installation to complete.";
        return BindOutcome::Failed;
    }
    if (exit_code != 0) {
        err = "wdi-simple.exe exited with error code " + std::to_string(exit_code) + ".";
        return BindOutcome::Failed;
    }

    Sleep(1200);
    std::string disc_err;
    auto refreshed = discover_uac2_devices(disc_err);
    for (const auto& d : refreshed) {
        if (d.vid == dev.vid && d.pid == dev.pid &&
            (dev.mi < 0 || d.mi == dev.mi || d.mi < 0)) {
            details = "Bound " + d.display_name() + " (" + d.interface_label() +
                      ") -> service=" + (d.current_service.empty() ? "unknown" : d.current_service);
            if (d.is_bound_ready()) {
                return BindOutcome::Success;
            }
        }
    }

    details = "libusbK installer finished cleanly; reconnect or refresh if Windows is still finalizing PnP.";
    return BindOutcome::Success;
}

bool download_and_launch_zadig(std::wstring& downloaded_path, std::string& err) {
    downloaded_path.clear();
    err.clear();

    const std::wstring target = get_tools_dir() + L"\\zadig.exe";
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const bool already_cached =
        GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &fad) &&
        ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow) > 1000000ULL;

    if (!already_cached) {
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host[256]{};
        wchar_t path[1024]{};
        uc.lpszHostName = host;
        uc.dwHostNameLength = 256;
        uc.lpszUrlPath = path;
        uc.dwUrlPathLength = 1024;
        if (!WinHttpCrackUrl(kZadigUrl, 0, 0, &uc)) {
            err = "WinHttpCrackUrl failed for Zadig URL.";
            return false;
        }

        HINTERNET hSession = WinHttpOpen(
            L"AntiPopDacConfigurator/1.0",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
        if (!hSession) {
            err = "WinHttpOpen failed: " + format_win32_err(GetLastError());
            return false;
        }

        DWORD redir_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redir_policy, sizeof(redir_policy));

        HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
        if (!hConnect) {
            err = "WinHttpConnect failed: " + format_win32_err(GetLastError());
            WinHttpCloseHandle(hSession);
            return false;
        }

        const DWORD req_flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(
            hConnect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES, req_flags);
        if (!hRequest) {
            err = "WinHttpOpenRequest failed: " + format_win32_err(GetLastError());
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return false;
        }

        bool download_ok = false;
        const std::wstring tmp = target + L".tmp";
        if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr)) {
            DWORD status_code = 0;
            DWORD status_sz = sizeof(status_code);
            WinHttpQueryHeaders(
                hRequest,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &status_code,
                &status_sz,
                WINHTTP_NO_HEADER_INDEX);

            if (status_code >= 200 && status_code < 300) {
                HANDLE hFile = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hFile != INVALID_HANDLE_VALUE) {
                    std::vector<uint8_t> buf(32768);
                    DWORD avail = 0;
                    bool write_ok = true;
                    while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                        DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
                        DWORD read_now = 0;
                        if (!WinHttpReadData(hRequest, buf.data(), to_read, &read_now)) {
                            write_ok = false;
                            break;
                        }
                        if (read_now == 0) {
                            break;
                        }
                        DWORD written = 0;
                        if (!WriteFile(hFile, buf.data(), read_now, &written, nullptr) || written != read_now) {
                            write_ok = false;
                            break;
                        }
                    }
                    CloseHandle(hFile);
                    if (write_ok && MoveFileExW(tmp.c_str(), target.c_str(),
                                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                        download_ok = true;
                    } else {
                        DeleteFileW(tmp.c_str());
                    }
                }
            } else {
                err = "HTTP status " + std::to_string(status_code) + " downloading Zadig.";
            }
        } else {
            err = "WinHTTP download failed: " + format_win32_err(GetLastError());
        }

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);

        if (!download_ok) {
            if (err.empty()) {
                err = "Failed to download Zadig.";
            }
            return false;
        }
    }

    HINSTANCE res = ShellExecuteW(nullptr, L"runas", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(res) <= 32) {
        err = "Failed to launch Zadig (code " + std::to_string(reinterpret_cast<INT_PTR>(res)) + ").";
        return false;
    }

    downloaded_path = target;
    return true;
}

bool restore_dac_usbaudio2_elevated_worker(
    const std::wstring& instance_id,
    const std::wstring& oem_inf,
    std::string& log_out,
    std::string& err)
{
    log_out.clear();
    err.clear();

    if (instance_id.empty()) {
        err = "Device instance ID is empty.";
        return false;
    }

    std::ostringstream oss;
    if (is_safe_oem_inf(oem_inf)) {
        DWORD code = 0;
        std::string cmd_out;
        std::string cmd_err;
        std::wstring cmd = L"pnputil.exe /delete-driver \"" + oem_inf + L"\" /uninstall /force";
        if (run_command_captured(cmd, code, cmd_out, cmd_err)) {
            oss << "[delete-driver exit=" << code << "]\n" << cmd_out << "\n";
        } else {
            oss << "[delete-driver error] " << cmd_err << "\n";
        }
    } else if (!oem_inf.empty()) {
        oss << "[skip delete-driver] Preserving inbox INF: " << wide_to_utf8(oem_inf) << "\n";
    }

    {
        DWORD code = 0;
        std::string cmd_out;
        std::string cmd_err;
        std::wstring cmd = L"pnputil.exe /remove-device \"" + instance_id + L"\"";
        if (!run_command_captured(cmd, code, cmd_out, cmd_err)) {
            err = cmd_err;
            log_out = oss.str();
            return false;
        }
        oss << "[remove-device exit=" << code << "]\n" << cmd_out << "\n";
    }

    {
        DWORD code = 0;
        std::string cmd_out;
        std::string cmd_err;
        std::wstring cmd = L"pnputil.exe /scan-devices";
        if (!run_command_captured(cmd, code, cmd_out, cmd_err)) {
            err = cmd_err;
            log_out = oss.str();
            return false;
        }
        oss << "[scan-devices exit=" << code << "]\n" << cmd_out << "\n";
    }

    log_out = oss.str();
    return true;
}

BindOutcome restore_dac_usbaudio2(const Uac2DeviceRecord& dev, std::string& details, std::string& err) {
    details.clear();
    err.clear();

    if (dev.instance_id.empty()) {
        err = "No Windows PnP Instance ID available for the selected DAC.";
        return BindOutcome::Failed;
    }

    const std::wstring inst_w = utf8_to_wide(dev.instance_id);
    const std::wstring inf_w = utf8_to_wide(dev.driver_inf);
    std::string worker_log;

    if (IsUserAnAdmin()) {
        if (!restore_dac_usbaudio2_elevated_worker(inst_w, inf_w, worker_log, err)) {
            details = worker_log;
            return BindOutcome::Failed;
        }
    } else {
        wchar_t tmp_dir[MAX_PATH]{};
        DWORD tmp_len = GetTempPathW(MAX_PATH, tmp_dir);
        if (tmp_len == 0 || tmp_len >= MAX_PATH) {
            err = "GetTempPathW failed.";
            return BindOutcome::Failed;
        }
        std::wstring result_file = std::wstring(tmp_dir) + L"AntiPopDacRestore_" +
                                   std::to_wstring(GetCurrentProcessId()) + L"_" +
                                   std::to_wstring(GetTickCount()) + L".txt";
        DeleteFileW(result_file.c_str());

        const std::wstring self_exe = get_current_exe_path_local();
        std::wstring params = L"--elevated-restore \"" + inst_w + L"\" \"" + inf_w + L"\" \"" + result_file + L"\"";

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"runas";
        sei.lpFile = self_exe.c_str();
        sei.lpParameters = params.c_str();
        sei.nShow = SW_HIDE;

        if (!ShellExecuteExW(&sei)) {
            DWORD gle = GetLastError();
            if (gle == ERROR_CANCELLED) {
                err = "Administrator elevation was cancelled by the user.";
                return BindOutcome::UserCancelled;
            }
            err = "Failed to elevate restore worker: " + format_win32_err(gle);
            return BindOutcome::Failed;
        }

        DWORD wait_res = WAIT_OBJECT_0;
        DWORD exit_code = 1;
        if (sei.hProcess != nullptr) {
            wait_res = WaitForSingleObject(sei.hProcess, 60000);
            if (wait_res == WAIT_OBJECT_0) {
                GetExitCodeProcess(sei.hProcess, &exit_code);
            }
            CloseHandle(sei.hProcess);
        }

        read_utf8_file(result_file, worker_log);
        DeleteFileW(result_file.c_str());

        if (wait_res != WAIT_OBJECT_0) {
            err = "Timed out waiting for elevated restore helper.";
            return BindOutcome::Failed;
        }
        if (exit_code != 0) {
            err = worker_log.empty()
                ? ("Restore worker exited with code " + std::to_string(exit_code) + ".")
                : worker_log;
            return BindOutcome::Failed;
        }
    }

    Sleep(1500);
    std::string disc_err;
    auto refreshed = discover_uac2_devices(disc_err);
    for (const auto& d : refreshed) {
        if (d.vid == dev.vid && d.pid == dev.pid && (dev.mi < 0 || d.mi == dev.mi || d.mi < 0)) {
            details = "Restored " + d.display_name() + " (" + d.interface_label() +
                      ") -> service=" + (d.current_service.empty() ? "re-enumerating" : d.current_service);
            return BindOutcome::Success;
        }
    }

    details = "Restore commands completed cleanly. Unplug/replug the DAC if Windows has not finished re-enumerating.";
    return BindOutcome::Success;
}

} // namespace echoa
