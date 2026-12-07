# Window Anti-Pop Adaptive DAC Driver

A **Vanguard-safe, Secure Boot compatible, pure user-mode USB Audio Class 2.0 (UAC2) adaptive audio driver & bridge** for Windows 10/11 DACs. Designed to eliminate USB audio popping, crackles, and DPC/GPU buffer underruns while gaming or multitasking—**without disabling Secure Boot, turning on `testsigning`, or installing unsigned kernel drivers**.

Originally created for the **Moondrop Echo-A**, and now expanded with **Universal UAC2 Discovery**, an **Equalizer APO-style Configurator GUI**, **multi-DAC switching**, **one-click WHQL `libusbK` binding & `usbaudio2.sys` rollback**, and **VB-Cable health verification**.

---

## How It Works

Windows' inbox `usbaudio2.sys` can suffer audible pops when heavy GPU interrupts (MSI/DPC spikes), USB power-saving states, or tight kernel buffers starve isochronous transfers. This project bypasses those kernel bottlenecks cleanly in user space:

```text
Windows Apps ─► VB-Audio Virtual Cable / Hi-Fi Cable ("CABLE Input" -> "CABLE Output")
             ─► WASAPI Capture (MMCSS "Pro Audio" + live Windows volume sync)
             ─► Lock-Free SPSC Ring Buffer (Auto Adaptive: 16 -> 24 -> 32 -> 48 ms)
             ─► PI Hermite Cubic Drift Resampler (tracks DAC clock & Async feedback)
             ─► WHQL libusbK (or WinUSB) Deep-Queued Isochronous OUT (24 ms / 4 ms URBs)
             ─► Any UAC2 USB DAC (Async, Adaptive, or Sync)
```

- **Riot Vanguard & Secure Boot Safe:** Uses WHQL-signed **`libusbK` (`v3.1.0.0`)** bound **strictly** to the DAC's UAC2 audio interface (`MI_xx` on composite DACs, or `Single` on non-composite DACs) with Windows 11 EcoQoS / background timer-throttling opt-out and 1 ms system timer resolution during playback. Hardware buttons / HID interfaces (`MI_02`/`MI_03`) and the USB Composite Parent remain untouched on Microsoft inbox drivers.
- **Zero-Dropout Adaptive Buffer:** Keeps the USB xHCI URB queue fixed at `24 ms / 4 ms` so hardware USB transfers never restart, while dynamically stepping only the software ring target (`16 -> 24 -> 32 -> 48 ms`) on underruns and stepping back down after every **5 clean minutes**.
- **Works Across Multiple DACs:** Plug in any UAC2 DAC—check multiple DACs in the Configurator so the Tray auto-connects to whichever DAC is plugged in, or switch DACs directly from the Tray menu.

---

## 3-Step Quickstart (Windows Installer / Portable Release)

### 1. Install or Extract
- **Windows Setup EXE (Recommended for most users):** Download `AntiPopDac-v1.1.3-win64-Setup.exe` from [GitHub Releases](https://github.com/Biribiribzzt/Window-Anti-Pop-Adaptive-DAC-Driver/releases) and run it (installs to `C:\Program Files\Window Anti-Pop Adaptive DAC` with bundled `wdi-simple.exe`, Start Menu shortcuts, optional auto-start, and Apps & Features uninstaller).
- **Windows Installer MSI:** Download `AntiPopDac-v1.1.3-win64.msi` for native Windows Installer / silent enterprise deployment (`msiexec /i AntiPopDac-v1.1.3-win64.msi /passive`).
- **Portable ZIP / From Source:** Extract `AntiPopDac-v1.1.3-win64-portable.zip` (or build from source below) and run **`antipop_dac_configurator.exe`**.

### 2. Configure Your DAC & Virtual Cable in the Configurator
Launch **Anti-Pop DAC Configurator** (`antipop_dac_configurator.exe`):

1. **Select your UAC2 DAC** from the live device table:
   - Check the **`Auto`** box for every DAC you want the Tray bridge to auto-connect to when plugged in.
   - Click **`Bind libusbK (Selected)`** (with UAC prompt) to bind WHQL `libusbK` specifically to that DAC's audio interface (`MI_xx`).
   - *(If `wdi-simple.exe` isn't bundled in a local source build, the Configurator automatically offers to download & open Zadig with your DAC's exact `VID:PID` and `MI_xx`.)*
2. **Check the Virtual Audio Cable Health Panel:**
   - Because VB-Audio's license prohibits redistributing VB-Cable binaries inside third-party packages, use the built-in buttons to click **`Download VB-Cable...`** (or Hi-Fi Cable), select your downloaded `.zip`/`.exe` with **`Run Downloaded Installer...`**, open **`Sound Settings`**, or click **`Disable USB Suspend`** (turns off hidden Windows USB Selective Suspend AC/DC policies that cause gaming USB dropouts).
   - Make sure both Playback (`CABLE Input`) and Recording (`CABLE Output`) are **Enabled**, set **`CABLE Input`** as your **Windows Default Playback Device**, and verify both sides share the **same sample rate** (e.g., `48000 Hz` or `96000 Hz`). For `192/384 kHz` with **Hi-Fi Cable**, set its Control Panel `Options -> Max Latency` to **`16384+` samples** (followed by a Windows reboot) so the virtual cable FIFO exceeds `30 ms`.

### 3. Save & Launch Tray
Click **`Save & Launch Tray`** (optionally check **Start Tray with Windows**).

- **Green icon:** Streaming cleanly (`0` ISO errors, `0` underruns)
- **Amber icon:** Waiting for DAC / reconnecting, or recovering after a glitch (auto-clears after 5 clean seconds)
- **Red icon:** Paused or audio input unavailable

Right-click the tray icon for live telemetry (`fill_ms`, `drift_ppm`, `Err`, `Underruns`, `CapGlitch`, `Overruns`, volume) and instant switching for:
- **DAC Device** (`Auto-Select Connected DAC`, specific DAC switch, `Open DAC Configurator...`)
- **Input Cable** (`Normal VB-Cable` vs `Hi-Fi Cable`)
- **Sample Rate** (`Auto (Match Windows)` or fixed `48 / 96 / 192 / 384 kHz`)
- **Buffer Size** (`Auto Adaptive 16-48 ms` or fixed `8 / 16 / 24 / 32 / 48 ms`)
- **Sync Windows Volume**, **Pause / Resume**, **Start with Windows**, **Open Log File**

> **Upgrading from v0.1 (`EchoAUac2`)?** Settings from `%LOCALAPPDATA%\EchoAUac2\config.ini` and the `EchoAUac2Tray` startup entry are migrated automatically to `%LOCALAPPDATA%\AntiPopDac`.

---

## Rollback to Stock Windows `usbaudio2.sys`

You can revert any DAC back to Microsoft's built-in USB Audio 2.0 driver at any time:

- **GUI (Recommended):** Open **Anti-Pop DAC Configurator**, select the DAC, and click **`Restore Stock usbaudio2`**.
- **PowerShell:** Preview or apply via:
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\scripts\rollback_usbaudio2.ps1
  # Run as Administrator to remove the oem*.inf driver package and rescan:
  powershell -ExecutionPolicy Bypass -File .\scripts\rollback_usbaudio2.ps1 -Apply
  ```

---

## CLI Reference (`antipop_dac_cli.exe`)

| Command | Description |
| --- | --- |
| `antipop_dac_cli.exe --list-dacs` | Auto-discover all connected UAC2 DACs (`VID:PID`, `MI_xx`, driver, sync type). |
| `antipop_dac_cli.exe --inspect` | Inspect USB UAC2 descriptors (works even on stock `usbaudio2.sys`), VB-Cable health, USB Selective Suspend state, and WASAPI endpoints. |
| `antipop_dac_cli.exe --disable-usb-suspend` | Disable hidden Windows USB Selective Suspend (AC + DC) on the active power plan without navigating Control Panel. |
| `antipop_dac_cli.exe --test-tone --rate 48000` | Stream a phase-continuous 440 Hz stereo sine wave directly over `libusbK`/`WinUSB`. |
| `antipop_dac_cli.exe --run --adaptive` | Run console bridge from `"CABLE Output"` to the auto-selected (or `--vid`/`--pid`/`--mi`) DAC with adaptive ring buffering. |

---

## Building from Source

### Requirements
- **MinGW-w64 (`g++` 13+ with C++20 & `windres`)** or **CMake 3.20+**
- Optional (for automated one-click binding without Zadig fallback): run `.\scripts\build_wdi_simple.ps1` (uses official `pbatard/libwdi` + WHQL `mcuee/libusbk`)
- Optional (for `.exe` / `.msi` installer generation): **Inno Setup 6** (`ISCC.exe`) and **WiX Toolset v5** (`wix` CLI + `WixToolset.UI.wixext` & `WixToolset.Util.wixext`)

### Build & Run Unit Tests
```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clean -Test
```

This builds `antipop_dac_cli.exe`, `antipop_dac_tray.exe`, `antipop_dac_configurator.exe`, and runs all 5 verification suites (`test_uac2_descriptors`, `test_audio_dsp`, `test_tray_config`, `antipop_dac_tray --self-test`, `antipop_dac_configurator --self-test`).

### Install Locally / Package Release Artifacts
```powershell
# Install binaries, Start Menu shortcuts & Apps/Features uninstaller:
powershell -ExecutionPolicy Bypass -File .\scripts\install.ps1 -LaunchConfigurator

# Build portable ZIP (and Setup EXE / MSI when Inno Setup 6 & WiX v5 are installed) into dist\:
powershell -ExecutionPolicy Bypass -File .\scripts\package_release.ps1
```

Or build with CMake:
```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
ctest --test-dir build --output-on-failure
```

---

## License

MIT License — see [LICENSE](LICENSE). Bundled optional `wdi-simple` helper (built in CI from `libwdi` / `libusbK`) uses LGPLv3/BSD components from their respective upstream projects; VB-Audio Virtual Cable remains governed by VB-Audio's own license and is not redistributed in this repository.
