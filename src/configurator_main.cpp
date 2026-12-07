#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef _WIN32_IE
#define _WIN32_IE 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dbt.h>
#include <shellapi.h>
#include <uxtheme.h>

#include "cable_health.hpp"
#include "driver_manager.hpp"
#include "tray_config.hpp"
#include "uac2_descriptors.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef BCM_SETSHIELD
#define BCM_SETSHIELD 0x160C
#endif
#ifndef LVS_EX_DOUBLEBUFFER
#define LVS_EX_DOUBLEBUFFER 0x00010000
#endif

namespace {

constexpr wchar_t kMutexName[] = L"Local\\AntiPopDacConfiguratorMutex";
constexpr wchar_t kWindowClass[] = L"AntiPopDacConfiguratorWindow";
constexpr wchar_t kWindowTitle[] = L"Anti-Pop Adaptive DAC Configurator";
constexpr wchar_t kTrayWindowClass[] = L"AntiPopDacTrayHiddenWindow";
constexpr wchar_t kLegacyTrayWindowClass[] = L"EchoAUac2TrayHiddenWindow";

constexpr UINT WM_APP_ACTION_DONE = WM_APP + 10;

enum ControlId : int {
    IDC_TITLE_LABEL = 101,
    IDC_SUBTITLE_LABEL = 102,
    IDC_DAC_GROUP = 103,
    IDC_DAC_LIST = 104,
    IDC_BTN_REFRESH = 105,
    IDC_BTN_BIND = 106,
    IDC_BTN_RESTORE = 107,
    IDC_BTN_REMOVE = 108,
    IDC_CABLE_GROUP = 109,
    IDC_CABLE_TEXT = 110,
    IDC_BTN_DL_CABLE = 111,
    IDC_BTN_RUN_CABLE = 112,
    IDC_BTN_MMSYS = 113,
    IDC_BTN_RECHECK_CABLE = 114,
    IDC_CHK_STARTUP = 115,
    IDC_CHK_AUTO_SELECT = 116,
    IDC_BTN_SAVE_LAUNCH = 117,
    IDC_BTN_CLOSE = 118,
    IDC_STATUSBAR = 119,
    IDC_BTN_USB_POWER = 120
};

struct DacRow {
    bool connected = false;
    bool enabled = true;
    echoa::Uac2DeviceRecord live;
    std::string display_name;
    uint16_t vid = 0;
    uint16_t pid = 0;
    int16_t mi = -1;
};

struct WorkerResult {
    bool is_bind = true;
    echoa::BindOutcome outcome = echoa::BindOutcome::Failed;
    echoa::Uac2DeviceRecord target_dev;
    std::string details;
    std::string error;
};

struct ConfiguratorApp {
    HWND hwnd = nullptr;
    HFONT title_font = nullptr;
    HFONT ui_font = nullptr;
    HFONT mono_font = nullptr;
    UINT dpi = 96;

    UINT msg_reload_tray = 0;
    UINT msg_release_usb = 0;

    HWND lbl_title = nullptr;
    HWND lbl_sub = nullptr;
    HWND grp_dac = nullptr;
    HWND lv_dac = nullptr;
    HWND btn_refresh = nullptr;
    HWND btn_bind = nullptr;
    HWND btn_restore = nullptr;
    HWND btn_remove = nullptr;

    HWND grp_cable = nullptr;
    HWND txt_cable = nullptr;
    HWND btn_dl_cable = nullptr;
    HWND btn_run_cable = nullptr;
    HWND btn_mmsys = nullptr;
    HWND btn_usb_power = nullptr;
    HWND btn_recheck_cable = nullptr;

    HWND chk_startup = nullptr;
    HWND chk_auto_select = nullptr;
    HWND btn_save_launch = nullptr;
    HWND btn_close = nullptr;
    HWND statusbar = nullptr;

    std::wstring config_path;
    echoa::TrayConfig cfg;
    std::vector<DacRow> rows;
    echoa::CableHealthReport cable_report;
    echoa::UsbPowerHealth usb_power;
    bool populating_list = false;
    std::atomic<bool> busy{false};
};

int scale_dpi(int px, UINT dpi) {
    return MulDiv(px, static_cast<int>(dpi), 96);
}

std::wstring get_current_exe_path() {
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

std::wstring get_exe_dir() {
    std::wstring exe = get_current_exe_path();
    size_t pos = exe.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return L".";
    }
    return exe.substr(0, pos);
}

bool write_utf8_file(const std::wstring& path, const std::string& content) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    size_t off = 0;
    while (off < content.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(content.size() - off, 65536));
        DWORD written = 0;
        if (!WriteFile(h, content.data() + off, chunk, &written, nullptr) || written == 0) {
            CloseHandle(h);
            return false;
        }
        off += written;
    }
    CloseHandle(h);
    return true;
}

std::string format_uac2_spec(const echoa::Uac2DeviceRecord& rec) {
    if (rec.topology.playback_alts.empty()) {
        return "-";
    }
    const auto& alt = rec.topology.playback_alts.front();
    std::string sync = "UAC2";
    switch (alt.sync_type) {
        case echoa::Uac2SyncType::Async: sync = "Async"; break;
        case echoa::Uac2SyncType::Adaptive: sync = "Adaptive"; break;
        case echoa::Uac2SyncType::Sync: sync = "Sync"; break;
        case echoa::Uac2SyncType::None: break;
    }
    uint8_t max_bits = 0;
    for (const auto& a : rec.topology.playback_alts) {
        max_bits = std::max(max_bits, a.bit_resolution);
    }
    std::ostringstream oss;
    oss << sync << " | " << static_cast<int>(max_bits) << "-bit | "
        << rec.topology.playback_alts.size() << " alt"
        << (rec.topology.playback_alts.size() == 1 ? "" : "s");
    return oss.str();
}

std::string format_vid_pid(uint16_t vid, uint16_t pid) {
    std::ostringstream oss;
    oss << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << vid
        << ":" << std::setw(4) << std::setfill('0') << pid;
    return oss.str();
}

std::string format_mi_label(int16_t mi) {
    if (mi < 0) {
        return "Single";
    }
    std::ostringstream oss;
    oss << "MI_" << std::uppercase << std::hex << std::setw(2) << std::setfill('0') << (mi & 0xFF);
    return oss.str();
}

void set_status_text(ConfiguratorApp& app, const std::string& text) {
    if (app.statusbar) {
        std::wstring w = echoa::utf8_to_wide(text);
        SendMessageW(app.statusbar, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(w.c_str()));
    }
}

void create_scaled_fonts(ConfiguratorApp& app) {
    if (app.title_font) { DeleteObject(app.title_font); app.title_font = nullptr; }
    if (app.ui_font) { DeleteObject(app.ui_font); app.ui_font = nullptr; }
    if (app.mono_font) { DeleteObject(app.mono_font); app.mono_font = nullptr; }

    app.title_font = CreateFontW(
        -scale_dpi(18, app.dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    app.ui_font = CreateFontW(
        -scale_dpi(13, app.dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    app.mono_font = CreateFontW(
        -scale_dpi(12, app.dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        FIXED_PITCH | FF_MODERN, L"Consolas");

    HWND controls[] = {
        app.lbl_sub, app.grp_dac, app.lv_dac, app.btn_refresh, app.btn_bind, app.btn_restore,
        app.btn_remove, app.grp_cable, app.btn_dl_cable, app.btn_run_cable, app.btn_mmsys,
        app.btn_usb_power, app.btn_recheck_cable, app.chk_startup, app.chk_auto_select,
        app.btn_save_launch, app.btn_close, app.statusbar
    };
    for (HWND c : controls) {
        if (c && app.ui_font) {
            SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(app.ui_font), TRUE);
        }
    }
    if (app.lbl_title && app.title_font) {
        SendMessageW(app.lbl_title, WM_SETFONT, reinterpret_cast<WPARAM>(app.title_font), TRUE);
    }
    if (app.txt_cable && app.mono_font) {
        SendMessageW(app.txt_cable, WM_SETFONT, reinterpret_cast<WPARAM>(app.mono_font), TRUE);
    }
}

void layout_controls(ConfiguratorApp& app) {
    if (!app.hwnd) {
        return;
    }
    RECT rc{};
    GetClientRect(app.hwnd, &rc);
    const int cw = std::max(scale_dpi(720, app.dpi), static_cast<int>(rc.right - rc.left));
    const int ch = std::max(scale_dpi(500, app.dpi), static_cast<int>(rc.bottom - rc.top));
    const int m = scale_dpi(14, app.dpi);
    const int gap = scale_dpi(8, app.dpi);
    const int sb_h = scale_dpi(24, app.dpi);
    const int btn_h = scale_dpi(30, app.dpi);

    if (app.statusbar) {
        SendMessageW(app.statusbar, WM_SIZE, 0, 0);
    }

    int y = m;
    const int content_w = cw - 2 * m;

    MoveWindow(app.lbl_title, m, y, content_w, scale_dpi(26, app.dpi), TRUE);
    y += scale_dpi(26, app.dpi);
    MoveWindow(app.lbl_sub, m, y, content_w, scale_dpi(20, app.dpi), TRUE);
    y += scale_dpi(26, app.dpi);

    const int bottom_bar_h = scale_dpi(40, app.dpi);
    const int cable_grp_h = scale_dpi(176, app.dpi);
    const int dac_grp_h = std::max(scale_dpi(170, app.dpi), ch - sb_h - bottom_bar_h - cable_grp_h - y - gap * 2 - m);

    // DAC group
    MoveWindow(app.grp_dac, m, y, content_w, dac_grp_h, TRUE);
    const int inner_x = m + scale_dpi(12, app.dpi);
    const int inner_w = content_w - scale_dpi(24, app.dpi);
    const int lv_y = y + scale_dpi(22, app.dpi);
    const int lv_h = std::max(scale_dpi(90, app.dpi), dac_grp_h - scale_dpi(22, app.dpi) - btn_h - scale_dpi(20, app.dpi));
    MoveWindow(app.lv_dac, inner_x, lv_y, inner_w, lv_h, TRUE);

    const int dac_btn_y = lv_y + lv_h + scale_dpi(8, app.dpi);
    int bx = inner_x;
    const int w_ref = scale_dpi(95, app.dpi);
    const int w_bind = scale_dpi(195, app.dpi);
    const int w_rest = scale_dpi(195, app.dpi);
    const int w_rem = scale_dpi(155, app.dpi);
    MoveWindow(app.btn_refresh, bx, dac_btn_y, w_ref, btn_h, TRUE); bx += w_ref + gap;
    MoveWindow(app.btn_bind, bx, dac_btn_y, w_bind, btn_h, TRUE); bx += w_bind + gap;
    MoveWindow(app.btn_restore, bx, dac_btn_y, w_rest, btn_h, TRUE); bx += w_rest + gap;
    MoveWindow(app.btn_remove, bx, dac_btn_y, w_rem, btn_h, TRUE);

    y += dac_grp_h + gap;

    // Cable health group
    MoveWindow(app.grp_cable, m, y, content_w, cable_grp_h, TRUE);
    const int cable_txt_y = y + scale_dpi(22, app.dpi);
    const int cable_txt_h = cable_grp_h - scale_dpi(22, app.dpi) - btn_h - scale_dpi(20, app.dpi);
    MoveWindow(app.txt_cable, inner_x, cable_txt_y, inner_w, cable_txt_h, TRUE);

    const int cbtn_y = cable_txt_y + cable_txt_h + scale_dpi(8, app.dpi);
    bx = inner_x;
    const int w_dl = scale_dpi(138, app.dpi);
    const int w_run = scale_dpi(152, app.dpi);
    const int w_mmsys = scale_dpi(124, app.dpi);
    const int w_usb_pwr = scale_dpi(146, app.dpi);
    const int w_rech = scale_dpi(78, app.dpi);
    MoveWindow(app.btn_dl_cable, bx, cbtn_y, w_dl, btn_h, TRUE); bx += w_dl + gap;
    MoveWindow(app.btn_run_cable, bx, cbtn_y, w_run, btn_h, TRUE); bx += w_run + gap;
    MoveWindow(app.btn_mmsys, bx, cbtn_y, w_mmsys, btn_h, TRUE); bx += w_mmsys + gap;
    MoveWindow(app.btn_usb_power, bx, cbtn_y, w_usb_pwr, btn_h, TRUE); bx += w_usb_pwr + gap;
    MoveWindow(app.btn_recheck_cable, bx, cbtn_y, w_rech, btn_h, TRUE);

    // Bottom bar
    const int bbar_y = ch - sb_h - bottom_bar_h + scale_dpi(4, app.dpi);
    MoveWindow(app.chk_startup, m, bbar_y + scale_dpi(4, app.dpi), scale_dpi(200, app.dpi), scale_dpi(24, app.dpi), TRUE);
    MoveWindow(app.chk_auto_select, m + scale_dpi(208, app.dpi), bbar_y + scale_dpi(4, app.dpi), scale_dpi(220, app.dpi), scale_dpi(24, app.dpi), TRUE);

    const int w_close = scale_dpi(90, app.dpi);
    const int w_launch = scale_dpi(165, app.dpi);
    MoveWindow(app.btn_close, cw - m - w_close, bbar_y, w_close, btn_h, TRUE);
    MoveWindow(app.btn_save_launch, cw - m - w_close - gap - w_launch, bbar_y, w_launch, btn_h, TRUE);
}

void sync_profiles_from_rows(ConfiguratorApp& app) {
    app.cfg.profiles.clear();
    for (const auto& r : app.rows) {
        if (r.vid == 0 || r.pid == 0) {
            continue;
        }
        echoa::DacProfile p;
        p.name = r.display_name;
        p.vid = r.vid;
        p.pid = r.pid;
        p.mi = r.mi;
        p.enabled = r.enabled;
        app.cfg.profiles.push_back(std::move(p));
    }

    const int sel = ListView_GetNextItem(app.lv_dac, -1, LVNI_SELECTED);
    if (sel >= 0 && static_cast<size_t>(sel) < app.rows.size()) {
        app.cfg.vid = app.rows[sel].vid;
        app.cfg.pid = app.rows[sel].pid;
        app.cfg.mi = app.rows[sel].mi;
    } else if (app.cfg.vid == 0 && !app.rows.empty()) {
        app.cfg.vid = app.rows[0].vid;
        app.cfg.pid = app.rows[0].pid;
        app.cfg.mi = app.rows[0].mi;
    }
}

void update_button_states(ConfiguratorApp& app) {
    const bool idle = !app.busy.load();
    const int sel = ListView_GetNextItem(app.lv_dac, -1, LVNI_SELECTED);
    const bool has_sel = (sel >= 0 && static_cast<size_t>(sel) < app.rows.size());
    const bool sel_connected = has_sel && app.rows[sel].connected;
    const bool sel_offline = has_sel && !app.rows[sel].connected;
    const bool sel_can_restore = sel_connected && !app.rows[sel].live.instance_id.empty() &&
                                 app.rows[sel].live.is_bound_ready();

    EnableWindow(app.btn_refresh, idle ? TRUE : FALSE);
    EnableWindow(app.btn_bind, (idle && sel_connected) ? TRUE : FALSE);
    EnableWindow(app.btn_restore, (idle && sel_can_restore) ? TRUE : FALSE);
    EnableWindow(app.btn_remove, (idle && sel_offline) ? TRUE : FALSE);
    EnableWindow(app.btn_dl_cable, idle ? TRUE : FALSE);
    EnableWindow(app.btn_run_cable, idle ? TRUE : FALSE);
    EnableWindow(app.btn_mmsys, idle ? TRUE : FALSE);
    EnableWindow(app.btn_usb_power, idle ? TRUE : FALSE);
    EnableWindow(app.btn_recheck_cable, idle ? TRUE : FALSE);
    EnableWindow(app.btn_save_launch, idle ? TRUE : FALSE);
    EnableWindow(app.lv_dac, idle ? TRUE : FALSE);
}

void refresh_dac_list(ConfiguratorApp& app) {
    int prev_sel = ListView_GetNextItem(app.lv_dac, -1, LVNI_SELECTED);
    uint16_t prev_vid = 0;
    uint16_t prev_pid = 0;
    int16_t prev_mi = -1;
    if (prev_sel >= 0 && static_cast<size_t>(prev_sel) < app.rows.size()) {
        prev_vid = app.rows[prev_sel].vid;
        prev_pid = app.rows[prev_sel].pid;
        prev_mi = app.rows[prev_sel].mi;
    }

    std::string disc_err;
    std::vector<echoa::Uac2DeviceRecord> live_devs = echoa::discover_uac2_devices(disc_err);

    std::vector<DacRow> merged;
    auto find_profile = [&](uint16_t vid, uint16_t pid, int16_t mi) -> const echoa::DacProfile* {
        for (const auto& p : app.cfg.profiles) {
            if (p.vid == vid && p.pid == pid && (p.mi == mi || p.mi < 0 || mi < 0)) {
                return &p;
            }
        }
        return nullptr;
    };

    for (const auto& ld : live_devs) {
        DacRow row;
        row.connected = true;
        row.live = ld;
        row.vid = ld.vid;
        row.pid = ld.pid;
        row.mi = ld.mi;
        row.display_name = ld.display_name();
        const auto* prof = find_profile(ld.vid, ld.pid, ld.mi);
        row.enabled = (prof != nullptr) ? prof->enabled : true;
        merged.push_back(std::move(row));
    }

    for (const auto& prof : app.cfg.profiles) {
        if (prof.vid == 0 || prof.pid == 0) {
            continue;
        }
        bool matched_live = false;
        for (const auto& r : merged) {
            if (r.vid == prof.vid && r.pid == prof.pid &&
                (r.mi == prof.mi || r.mi < 0 || prof.mi < 0)) {
                matched_live = true;
                break;
            }
        }
        if (!matched_live) {
            DacRow row;
            row.connected = false;
            row.vid = prof.vid;
            row.pid = prof.pid;
            row.mi = prof.mi;
            row.display_name = prof.name.empty() ? ("Saved DAC (" + format_vid_pid(prof.vid, prof.pid) + ")") : prof.name;
            row.enabled = prof.enabled;
            merged.push_back(std::move(row));
        }
    }

    app.rows = std::move(merged);

    app.populating_list = true;
    ListView_DeleteAllItems(app.lv_dac);
    int select_idx = 0;
    for (int i = 0; i < static_cast<int>(app.rows.size()); ++i) {
        const auto& r = app.rows[i];
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = i;
        std::wstring empty = L"";
        item.pszText = empty.data();
        ListView_InsertItem(app.lv_dac, &item);

        std::wstring col_name = echoa::utf8_to_wide(r.display_name);
        std::wstring col_vp = echoa::utf8_to_wide(format_vid_pid(r.vid, r.pid));
        std::wstring col_if = echoa::utf8_to_wide(format_mi_label(r.mi));
        std::wstring col_drv = echoa::utf8_to_wide(
            r.connected ? (r.live.current_service.empty() ? "Unknown" : r.live.current_service) : "Offline");
        std::wstring col_spec = echoa::utf8_to_wide(r.connected ? format_uac2_spec(r.live) : "-");
        std::string status_str = "Offline (Unplugged)";
        if (r.connected) {
            if (r.live.is_bound_ready()) {
                status_str = "Ready for Bridge (" + r.live.current_service + ")";
            } else {
                status_str = "Needs libusbK Binding (currently " +
                             (r.live.current_service.empty() ? "unknown" : r.live.current_service) + ")";
            }
        }
        std::wstring col_stat = echoa::utf8_to_wide(status_str);

        ListView_SetItemText(app.lv_dac, i, 1, col_name.data());
        ListView_SetItemText(app.lv_dac, i, 2, col_vp.data());
        ListView_SetItemText(app.lv_dac, i, 3, col_if.data());
        ListView_SetItemText(app.lv_dac, i, 4, col_drv.data());
        ListView_SetItemText(app.lv_dac, i, 5, col_spec.data());
        ListView_SetItemText(app.lv_dac, i, 6, col_stat.data());
        ListView_SetCheckState(app.lv_dac, i, r.enabled ? TRUE : FALSE);

        if (prev_vid != 0 && r.vid == prev_vid && r.pid == prev_pid && r.mi == prev_mi) {
            select_idx = i;
        } else if (prev_vid == 0 && r.vid == app.cfg.vid && r.pid == app.cfg.pid) {
            select_idx = i;
        }
    }
    if (!app.rows.empty()) {
        ListView_SetItemState(app.lv_dac, select_idx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    app.populating_list = false;

    if (!disc_err.empty()) {
        set_status_text(app, "USB scan error: " + disc_err);
    } else if (live_devs.empty()) {
        set_status_text(app, "No connected UAC2 USB DACs detected. Plug in a DAC and click Refresh.");
    } else {
        set_status_text(app, "Detected " + std::to_string(live_devs.size()) + " connected UAC2 DAC(s).");
    }

    update_button_states(app);
}

void refresh_cable_health(ConfiguratorApp& app) {
    app.cable_report = echoa::inspect_virtual_cables();
    app.usb_power = echoa::query_usb_selective_suspend();
    const bool usb_suspend_on =
        app.usb_power.ac_selective_suspend_enabled || app.usb_power.dc_selective_suspend_enabled;
    std::ostringstream oss;
    oss << "Default Playback : "
        << (app.cable_report.default_playback_name.empty() ? "(Unknown)" : app.cable_report.default_playback_name)
        << "\r\n"
        << "VB-Cable (Std)   : " << app.cable_report.normal_cable.detail << "\r\n"
        << "Hi-Fi Cable      : " << app.cable_report.hifi_cable.detail << "\r\n"
        << "USB Suspend      : " << app.usb_power.detail;
    if (!app.cable_report.warnings.empty()) {
        oss << "\r\nAction Needed    : " << app.cable_report.warnings.front();
    } else if (usb_suspend_on) {
        oss << "\r\nAction Needed    : Click \"Disable USB Suspend\" to stop Windows USB selective suspend during gaming.";
    } else {
        oss << "\r\nHealth Check     : All virtual cable & USB power checks passed.";
    }
    std::wstring w = echoa::utf8_to_wide(oss.str());
    SetWindowTextW(app.txt_cable, w.c_str());
}

void notify_tray_release_usb(const ConfiguratorApp& app) {
    const wchar_t* classes[] = {kTrayWindowClass, kLegacyTrayWindowClass};
    for (const wchar_t* cls : classes) {
        HWND tray = FindWindowW(cls, nullptr);
        if (tray && app.msg_release_usb != 0) {
            DWORD_PTR res = 0;
            SendMessageTimeoutW(tray, app.msg_release_usb, 0, 0, SMTO_ABORTIFHUNG, 3000, &res);
        }
    }
}

void save_config_from_ui(ConfiguratorApp& app) {
    app.cfg.auto_select_dac = (SendMessageW(app.chk_auto_select, BM_GETCHECK, 0, 0) == BST_CHECKED);
    sync_profiles_from_rows(app);
    echoa::save_tray_config(app.config_path, app.cfg);

    const bool want_startup = (SendMessageW(app.chk_startup, BM_GETCHECK, 0, 0) == BST_CHECKED);
    const std::wstring tray_exe = get_exe_dir() + L"\\antipop_dac_tray.exe";
    if (want_startup) {
        if (GetFileAttributesW(tray_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::string reg_err;
            echoa::set_startup_enabled(true, tray_exe, reg_err);
        }
    } else {
        std::string reg_err;
        echoa::set_startup_enabled(false, L"", reg_err);
    }
}

void start_bind_or_restore(ConfiguratorApp& app, bool is_bind) {
    const int sel = ListView_GetNextItem(app.lv_dac, -1, LVNI_SELECTED);
    if (sel < 0 || static_cast<size_t>(sel) >= app.rows.size() || !app.rows[sel].connected) {
        MessageBoxW(app.hwnd, L"Select a connected UAC2 DAC from the list first.",
                    kWindowTitle, MB_ICONINFORMATION | MB_OK);
        return;
    }

    const echoa::Uac2DeviceRecord dev = app.rows[sel].live;
    if (!is_bind && dev.instance_id.empty()) {
        MessageBoxW(app.hwnd, L"No PnP device instance ID found for the selected DAC.",
                    kWindowTitle, MB_ICONWARNING | MB_OK);
        return;
    }

    save_config_from_ui(app);
    notify_tray_release_usb(app);

    app.busy.store(true);
    update_button_states(app);
    set_status_text(
        app,
        is_bind
            ? ("Binding WHQL libusbK to " + dev.display_name() + " (" + dev.interface_label() + ")...")
            : ("Restoring stock usbaudio2.sys on " + dev.display_name() + " (" + dev.interface_label() + ")..."));

    HWND hwnd = app.hwnd;
    std::thread([hwnd, dev, is_bind]() {
        auto* res = new WorkerResult();
        res->is_bind = is_bind;
        res->target_dev = dev;
        if (is_bind) {
            res->outcome = echoa::bind_dac_libusbk(dev, res->details, res->error);
        } else {
            res->outcome = echoa::restore_dac_usbaudio2(dev, res->details, res->error);
        }
        PostMessageW(hwnd, WM_APP_ACTION_DONE, 0, reinterpret_cast<LPARAM>(res));
    }).detach();
}

void handle_worker_done(ConfiguratorApp& app, WorkerResult* res) {
    if (!res) {
        return;
    }
    app.busy.store(false);
    refresh_dac_list(app);
    refresh_cable_health(app);

    if (res->outcome == echoa::BindOutcome::Success) {
        sync_profiles_from_rows(app);
        app.cfg.vid = res->target_dev.vid;
        app.cfg.pid = res->target_dev.pid;
        app.cfg.mi = res->target_dev.mi;
        echoa::save_tray_config(app.config_path, app.cfg);

        // Wake tray to reload config & resume streaming if it was paused for USB release.
        HWND tray = FindWindowW(kTrayWindowClass, nullptr);
        if (tray && app.msg_reload_tray != 0) {
            PostMessageW(tray, app.msg_reload_tray, 0, 0);
        }

        set_status_text(app, res->details);
        std::wstring msg = echoa::utf8_to_wide(
            res->details + "\n\nClick 'Save & Launch Tray' (or resume the Tray) to stream audio.");
        MessageBoxW(app.hwnd, msg.c_str(), kWindowTitle, MB_ICONINFORMATION | MB_OK);
    } else if (res->outcome == echoa::BindOutcome::UserCancelled) {
        set_status_text(app, "Operation cancelled at UAC prompt.");
    } else if (res->outcome == echoa::BindOutcome::HelperMissing) {
        set_status_text(app, "wdi-simple.exe not bundled; Zadig fallback available.");
        std::ostringstream msg;
        msg << "Automated helper 'wdi-simple.exe' is not present in this build folder.\n\n"
            << "Would you like to automatically download & launch Zadig (v2.9) now?\n\n"
            << "In Zadig:\n"
            << "  1. Enable Options -> List All Devices\n"
            << "  2. Select: " << res->target_dev.display_name()
            << " (VID " << res->target_dev.vid_pid_hex()
            << ", " << res->target_dev.interface_label() << ")\n"
            << "  3. Set target driver to libusbK (v3.1.0.0) and click Replace Driver.\n"
            << "     (Do NOT select USB Composite Parent or HID interfaces.)";
        std::wstring wmsg = echoa::utf8_to_wide(msg.str());
        if (MessageBoxW(app.hwnd, wmsg.c_str(), kWindowTitle, MB_ICONQUESTION | MB_YESNO) == IDYES) {
            std::wstring zadig_path;
            std::string zerr;
            set_status_text(app, "Downloading Zadig to %LOCALAPPDATA%\\AntiPopDac\\tools...");
            if (!echoa::download_and_launch_zadig(zadig_path, zerr)) {
                std::wstring wzerr = echoa::utf8_to_wide("Failed to download/launch Zadig:\n" + zerr);
                MessageBoxW(app.hwnd, wzerr.c_str(), kWindowTitle, MB_ICONERROR | MB_OK);
            } else {
                set_status_text(app, "Zadig launched. Click Refresh after Replace Driver completes.");
            }
        }
    } else {
        set_status_text(app, "Driver operation failed.");
        std::wstring werr = echoa::utf8_to_wide(
            (res->is_bind ? "Failed to bind libusbK:\n" : "Failed to restore usbaudio2:\n") +
            res->error);
        MessageBoxW(app.hwnd, werr.c_str(), kWindowTitle, MB_ICONERROR | MB_OK);
    }

    delete res;
    update_button_states(app);
}

void save_and_launch_tray(ConfiguratorApp& app) {
    save_config_from_ui(app);

    HWND tray = FindWindowW(kTrayWindowClass, nullptr);
    if (tray) {
        if (app.msg_reload_tray != 0) {
            PostMessageW(tray, app.msg_reload_tray, 0, 0);
        }
        set_status_text(app, "Saved config and signaled running Anti-Pop Tray to reload.");
        MessageBoxW(app.hwnd, L"Configuration saved and applied to the running Anti-Pop DAC Tray.",
                    kWindowTitle, MB_ICONINFORMATION | MB_OK);
        return;
    }

    // Stop legacy tray if running so it doesn't hold the USB handle
    HWND legacy_tray = FindWindowW(kLegacyTrayWindowClass, nullptr);
    if (legacy_tray) {
        PostMessageW(legacy_tray, WM_CLOSE, 0, 0);
        Sleep(500);
    }

    const std::wstring tray_exe = get_exe_dir() + L"\\antipop_dac_tray.exe";
    if (GetFileAttributesW(tray_exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        set_status_text(app, "Saved config. antipop_dac_tray.exe not found next to configurator.");
        MessageBoxW(app.hwnd,
                    L"Configuration saved, but antipop_dac_tray.exe was not found in the same folder.",
                    kWindowTitle, MB_ICONWARNING | MB_OK);
        return;
    }

    HINSTANCE rc = ShellExecuteW(app.hwnd, L"open", tray_exe.c_str(), nullptr,
                                 get_exe_dir().c_str(), SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(rc) <= 32) {
        std::string err = "Failed to start antipop_dac_tray.exe (code " +
                          std::to_string(reinterpret_cast<INT_PTR>(rc)) + ").";
        std::wstring werr = echoa::utf8_to_wide(err);
        MessageBoxW(app.hwnd, werr.c_str(), kWindowTitle, MB_ICONERROR | MB_OK);
        return;
    }

    set_status_text(app, "Saved config and launched Anti-Pop DAC Tray.");
}

LRESULT CALLBACK configurator_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<ConfiguratorApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        app = static_cast<ConfiguratorApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (!app) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_CREATE: {
            app->hwnd = hwnd;
            HINSTANCE hi = GetModuleHandleW(nullptr);
            app->lbl_title = CreateWindowExW(
                0, L"STATIC", L"Window Anti-Pop Adaptive DAC Configurator",
                WS_CHILD | WS_VISIBLE | SS_LEFT,
                0, 0, 100, 24, hwnd, reinterpret_cast<HMENU>(IDC_TITLE_LABEL), hi, nullptr);
            app->lbl_sub = CreateWindowExW(
                0, L"STATIC",
                L"Select USB UAC2 DACs, bind WHQL libusbK safely (Vanguard/Secure Boot OK), and verify VB-Cable routing.",
                WS_CHILD | WS_VISIBLE | SS_LEFT,
                0, 0, 100, 20, hwnd, reinterpret_cast<HMENU>(IDC_SUBTITLE_LABEL), hi, nullptr);

            app->grp_dac = CreateWindowExW(
                0, L"BUTTON", L"USB UAC2 DAC Devices (Checked = Auto-Select Eligible)",
                WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(IDC_DAC_GROUP), hi, nullptr);
            app->lv_dac = CreateWindowExW(
                WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(IDC_DAC_LIST), hi, nullptr);
            ListView_SetExtendedListViewStyle(
                app->lv_dac,
                LVS_EX_FULLROWSELECT | LVS_EX_CHECKBOXES | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
            SetWindowTheme(app->lv_dac, L"Explorer", nullptr);

            struct ColSpec { const wchar_t* title; int width; };
            const ColSpec cols[] = {
                {L"Auto", 48},
                {L"DAC Device", 185},
                {L"VID:PID", 84},
                {L"Interface", 72},
                {L"Driver", 82},
                {L"UAC2 Spec", 150},
                {L"Status", 170}
            };
            for (int c = 0; c < static_cast<int>(sizeof(cols) / sizeof(cols[0])); ++c) {
                LVCOLUMNW lvc{};
                lvc.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
                lvc.cx = scale_dpi(cols[c].width, app->dpi);
                lvc.pszText = const_cast<wchar_t*>(cols[c].title);
                lvc.iSubItem = c;
                ListView_InsertColumn(app->lv_dac, c, &lvc);
            }

            app->btn_refresh = CreateWindowExW(
                0, L"BUTTON", L"Refresh",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 80, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_REFRESH), hi, nullptr);
            app->btn_bind = CreateWindowExW(
                0, L"BUTTON", L"Bind libusbK (Selected)",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 160, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_BIND), hi, nullptr);
            app->btn_restore = CreateWindowExW(
                0, L"BUTTON", L"Restore Stock usbaudio2",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 160, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_RESTORE), hi, nullptr);
            app->btn_remove = CreateWindowExW(
                0, L"BUTTON", L"Remove Offline Profile",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 140, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_REMOVE), hi, nullptr);

            SendMessageW(app->btn_bind, BCM_SETSHIELD, 0, TRUE);
            SendMessageW(app->btn_restore, BCM_SETSHIELD, 0, TRUE);

            app->grp_cable = CreateWindowExW(
                0, L"BUTTON", L"Virtual Audio Cable Health Check",
                WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(IDC_CABLE_GROUP), hi, nullptr);
            app->txt_cable = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                0, 0, 100, 80, hwnd, reinterpret_cast<HMENU>(IDC_CABLE_TEXT), hi, nullptr);
            app->btn_dl_cable = CreateWindowExW(
                0, L"BUTTON", L"Download VB-Cable...",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 140, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_DL_CABLE), hi, nullptr);
            app->btn_run_cable = CreateWindowExW(
                0, L"BUTTON", L"Run Downloaded Installer...",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 170, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_RUN_CABLE), hi, nullptr);
            app->btn_mmsys = CreateWindowExW(
                0, L"BUTTON", L"Sound Settings",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 120, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_MMSYS), hi, nullptr);
            app->btn_usb_power = CreateWindowExW(
                0, L"BUTTON", L"Disable USB Suspend",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 146, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_USB_POWER), hi, nullptr);
            app->btn_recheck_cable = CreateWindowExW(
                0, L"BUTTON", L"Re-check",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 90, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_RECHECK_CABLE), hi, nullptr);

            app->chk_startup = CreateWindowExW(
                0, L"BUTTON", L"Start Tray with Windows",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                0, 0, 180, 24, hwnd, reinterpret_cast<HMENU>(IDC_CHK_STARTUP), hi, nullptr);
            app->chk_auto_select = CreateWindowExW(
                0, L"BUTTON", L"Auto-Select Connected DAC",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                0, 0, 200, 24, hwnd, reinterpret_cast<HMENU>(IDC_CHK_AUTO_SELECT), hi, nullptr);
            app->btn_save_launch = CreateWindowExW(
                0, L"BUTTON", L"Save && Launch Tray",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                0, 0, 150, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_SAVE_LAUNCH), hi, nullptr);
            app->btn_close = CreateWindowExW(
                0, L"BUTTON", L"Close",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                0, 0, 80, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_CLOSE), hi, nullptr);

            app->statusbar = CreateStatusWindowW(WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, L"Ready", hwnd, IDC_STATUSBAR);

            SendMessageW(app->chk_startup, BM_SETCHECK, echoa::is_startup_enabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            SendMessageW(app->chk_auto_select, BM_SETCHECK, app->cfg.auto_select_dac ? BST_CHECKED : BST_UNCHECKED, 0);

            create_scaled_fonts(*app);
            layout_controls(*app);
            refresh_dac_list(*app);
            refresh_cable_health(*app);
            return 0;
        }

        case WM_SIZE:
            layout_controls(*app);
            return 0;

        case WM_DPICHANGED: {
            app->dpi = HIWORD(wParam);
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            create_scaled_fonts(*app);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }

        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<LPNMHDR>(lParam);
            if (nm && nm->idFrom == IDC_DAC_LIST && nm->code == LVN_ITEMCHANGED && !app->populating_list) {
                auto* nmlv = reinterpret_cast<LPNMLISTVIEW>(lParam);
                if (nmlv->iItem >= 0 && static_cast<size_t>(nmlv->iItem) < app->rows.size()) {
                    if ((nmlv->uChanged & LVIF_STATE) != 0) {
                        const bool checked = (ListView_GetCheckState(app->lv_dac, nmlv->iItem) != FALSE);
                        app->rows[nmlv->iItem].enabled = checked;
                    }
                }
                update_button_states(*app);
            }
            return 0;
        }

        case WM_DEVICECHANGE:
            if (!app->busy.load() &&
                (wParam == DBT_DEVNODES_CHANGED || wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE)) {
                refresh_dac_list(*app);
                refresh_cable_health(*app);
            }
            return TRUE;

        case WM_APP_ACTION_DONE:
            handle_worker_done(*app, reinterpret_cast<WorkerResult*>(lParam));
            return 0;

        case WM_COMMAND: {
            switch (LOWORD(wParam)) {
                case IDC_BTN_REFRESH:
                    refresh_dac_list(*app);
                    refresh_cable_health(*app);
                    break;
                case IDC_BTN_BIND:
                    start_bind_or_restore(*app, true);
                    break;
                case IDC_BTN_RESTORE:
                    start_bind_or_restore(*app, false);
                    break;
                case IDC_BTN_REMOVE: {
                    const int sel = ListView_GetNextItem(app->lv_dac, -1, LVNI_SELECTED);
                    if (sel >= 0 && static_cast<size_t>(sel) < app->rows.size() && !app->rows[sel].connected) {
                        app->rows.erase(app->rows.begin() + sel);
                        sync_profiles_from_rows(*app);
                        echoa::save_tray_config(app->config_path, app->cfg);
                        refresh_dac_list(*app);
                        set_status_text(*app, "Removed offline DAC profile.");
                    }
                    break;
                }
                case IDC_BTN_DL_CABLE:
                    ShellExecuteW(hwnd, L"open", L"https://vb-audio.com/Cable/", nullptr, nullptr, SW_SHOWNORMAL);
                    set_status_text(*app, "Opened https://vb-audio.com/Cable/ in browser.");
                    break;
                case IDC_BTN_RUN_CABLE: {
                    wchar_t file_buf[1024]{};
                    OPENFILENAMEW ofn{};
                    ofn.lStructSize = sizeof(ofn);
                    ofn.hwndOwner = hwnd;
                    ofn.lpstrFilter = L"VB-Cable Installer (*.zip;*.exe)\0*.zip;*.exe\0All Files (*.*)\0*.*\0";
                    ofn.lpstrFile = file_buf;
                    ofn.nMaxFile = sizeof(file_buf) / sizeof(file_buf[0]);
                    ofn.lpstrTitle = L"Select Downloaded VB-Cable or Hi-Fi Cable Installer";
                    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                    if (GetOpenFileNameW(&ofn)) {
                        std::string err;
                        if (!echoa::launch_downloaded_cable_installer(file_buf, err)) {
                            std::wstring werr = echoa::utf8_to_wide(err);
                            MessageBoxW(hwnd, werr.c_str(), kWindowTitle, MB_ICONERROR | MB_OK);
                        } else {
                            set_status_text(*app, "Launched VB-Cable setup. Click Re-check once installation finishes.");
                        }
                    }
                    break;
                }
                case IDC_BTN_MMSYS:
                    ShellExecuteW(hwnd, L"open", L"control.exe", L"mmsys.cpl", nullptr, SW_SHOWNORMAL);
                    set_status_text(*app, "Opened Windows Sound settings (mmsys.cpl).");
                    break;
                case IDC_BTN_USB_POWER: {
                    std::string pwr_detail;
                    std::string pwr_err;
                    const bool ok = echoa::disable_usb_selective_suspend(pwr_detail, pwr_err);
                    refresh_cable_health(*app);
                    if (ok) {
                        set_status_text(*app, "USB Selective Suspend: " + pwr_detail);
                    } else {
                        std::wstring werr = echoa::utf8_to_wide(
                            "Failed to disable USB Selective Suspend:\n" + pwr_err);
                        MessageBoxW(hwnd, werr.c_str(), kWindowTitle, MB_ICONWARNING | MB_OK);
                        set_status_text(*app, "USB Selective Suspend update failed.");
                    }
                    break;
                }
                case IDC_BTN_RECHECK_CABLE:
                    refresh_cable_health(*app);
                    set_status_text(*app, app->cable_report.summary_line());
                    break;
                case IDC_BTN_SAVE_LAUNCH:
                    save_and_launch_tray(*app);
                    break;
                case IDC_BTN_CLOSE:
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    break;
                default:
                    break;
            }
            return 0;
        }

        case WM_CLOSE:
            if (app->busy.load()) {
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            if (app->title_font) { DeleteObject(app->title_font); app->title_font = nullptr; }
            if (app->ui_font) { DeleteObject(app->ui_font); app->ui_font = nullptr; }
            if (app->mono_font) { DeleteObject(app->mono_font); app->mono_font = nullptr; }
            app->hwnd = nullptr;
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int run_self_test() {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES;
    if (!InitCommonControlsEx(&icc)) {
        return 1;
    }

    std::string disc_err;
    (void)echoa::discover_uac2_devices(disc_err);
    (void)echoa::inspect_virtual_cables();
    (void)echoa::query_usb_selective_suspend();

    wchar_t tmp_dir[MAX_PATH]{};
    DWORD len = GetTempPathW(MAX_PATH, tmp_dir);
    if (len == 0 || len >= MAX_PATH) {
        return 1;
    }
    const std::wstring tmp_cfg =
        std::wstring(tmp_dir) + L"antipop_cfg_selftest_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    DeleteFileW(tmp_cfg.c_str());

    echoa::TrayConfig out;
    out.auto_select_dac = true;
    out.vid = 0x3302;
    out.pid = 0x12C5;
    out.mi = 0;
    echoa::DacProfile p;
    p.name = "SelfTest DAC";
    p.vid = 0x3302;
    p.pid = 0x12C5;
    p.mi = 0;
    p.enabled = true;
    out.profiles.push_back(p);

    if (!echoa::save_tray_config(tmp_cfg, out)) {
        DeleteFileW(tmp_cfg.c_str());
        return 1;
    }
    echoa::TrayConfig in;
    if (!echoa::load_tray_config(tmp_cfg, in)) {
        DeleteFileW(tmp_cfg.c_str());
        return 1;
    }
    DeleteFileW(tmp_cfg.c_str());

    if (!in.auto_select_dac || in.profiles.size() != 1 || in.profiles[0].vid != 0x3302) {
        return 1;
    }
    return 0;
}

} // namespace

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, LPSTR /*lpCmdLine*/, int nCmdShow) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        if (argc >= 2 && wcscmp(argv[1], L"--self-test") == 0) {
            LocalFree(argv);
            return run_self_test();
        }
        if (argc >= 5 && wcscmp(argv[1], L"--elevated-restore") == 0) {
            std::wstring inst = argv[2];
            std::wstring inf = argv[3];
            std::wstring out_file = argv[4];
            LocalFree(argv);

            std::string log_out;
            std::string err;
            bool ok = echoa::restore_dac_usbaudio2_elevated_worker(inst, inf, log_out, err);
            std::string full = log_out;
            if (!err.empty()) {
                full += "\nError: " + err;
            }
            write_utf8_file(out_file, full);
            return ok ? 0 : 1;
        }
        LocalFree(argv);
    }

    HANDLE single_mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    if (!single_mutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kWindowClass, nullptr);
        if (existing) {
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        }
        CloseHandle(single_mutex);
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);

    ConfiguratorApp app;
    app.config_path = echoa::get_default_config_path();
    echoa::migrate_legacy_config_if_needed(app.config_path, echoa::get_legacy_config_path());
    if (!echoa::load_tray_config(app.config_path, app.cfg)) {
        echoa::save_tray_config(app.config_path, app.cfg);
    }
    app.msg_reload_tray = RegisterWindowMessageW(L"AntiPopDacReloadConfig");
    app.msg_release_usb = RegisterWindowMessageW(L"AntiPopDacReleaseUsb");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = configurator_wnd_proc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kWindowClass;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);

    if (!RegisterClassExW(&wc)) {
        CoUninitialize();
        CloseHandle(single_mutex);
        return 1;
    }

    app.dpi = GetDpiForSystem();
    const int win_w = scale_dpi(840, app.dpi);
    const int win_h = scale_dpi(600, app.dpi);

    HWND hwnd = CreateWindowExW(
        0,
        kWindowClass,
        kWindowTitle,
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, win_w, win_h,
        nullptr,
        nullptr,
        hInstance,
        &app);
    if (!hwnd) {
        UnregisterClassW(kWindowClass, hInstance);
        CoUninitialize();
        CloseHandle(single_mutex);
        return 1;
    }

    ShowWindow(hwnd, nCmdShow ? nCmdShow : SW_SHOWNORMAL);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    UnregisterClassW(kWindowClass, hInstance);
    CoUninitialize();
    CloseHandle(single_mutex);
    return static_cast<int>(msg.wParam);
}
