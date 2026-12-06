# Window Anti-Pop Adaptive DAC Driver

A Vanguard-safe, pure user-mode Windows USB Audio Class 2.0 (UAC2) adaptive audio bridge (built and tuned for the **Moondrop Echo-A** `VID_3302&PID_12C5`, and adaptable to other UAC2 DACs) that eliminates audio popping under high GPU/DPC load.

Instead of replacing or unsigned-patching kernel drivers (`usbaudio2.sys`)—which breaks Secure Boot and kernel anti-cheats like Riot Vanguard—this driver binds WHQL-signed **`libusbK` (`v3.1.0.0`)** strictly to the audio interface (`MI_00`) and streams deep-queued isochronous audio from a `HIGH_PRIORITY_CLASS` user-space bridge (with `WinUSB` kept as a secondary fallback):

```text
Windows Apps ─► VB-Audio Cable / Hi-Fi Cable ("CABLE Input" -> "CABLE Output")
             ─► WASAPI Capture (MMCSS Pro Audio)
             ─► Lock-Free SPSC Ring Buffer (Adaptive 16 -> 24 -> 32 -> 48 ms)
             ─► PI Hermite Cubic Drift Resampler + Live Windows Volume Sync
             ─► libusbK (or WinUSB) Per-Microframe Isochronous OUT (24 ms / 4 ms URBs)
             ─► USB UAC2 DAC (Moondrop Echo-A MI_00)
```

> **Why `libusbK (v3.1.0.0)` over `WinUSB` for Echo-A?**
> Live descriptor inspection on Echo-A shows an **Adaptive** isochronous OUT endpoint (`ep_out=0x07`, `bInterval=1`) whose `wMaxPacketSize` is sized for 384 kHz (`248 B` / `372 B` / `496 B`). `WinUSB`'s `WinUsb_WriteIsochPipeAsap` enforces full `MaximumBytesPerInterval` pacing, whereas **`libusbK`** (`libusbK.dll` loaded dynamically at runtime) allows exact per-microframe packet lengths (`48 B` / `36 B` per 125 µs microframe at 48 kHz) while remaining **WHQL-signed, Secure Boot compatible, and Riot Vanguard safe**.

---

## Prerequisites

1. **MinGW-w64 g++** (`C:\Strawberry\c\bin\g++.exe`, C++20) or **CMake 3.20+**.
2. **Zadig** ([zadig.akeo.ie](https://zadig.akeo.ie/)) for binding **`libusbK (v3.1.0.0)`** to `MI_00` only (also installs `libusbK.dll` to `System32`).
3. **VB-Audio Virtual Cable** ([vb-audio.com/Cable](https://vb-audio.com/Cable/)) for system-wide audio capture via `CABLE Output`.

---

## Build & Unit Tests

Run the PowerShell 5.1 build script (compiles `echoa_uac2.exe`, `echoa_uac2_tray.exe`, `test_uac2_descriptors.exe`, `test_audio_dsp.exe`, and `test_tray_config.exe` with `-std=c++20 -O2 -Wall -Wextra`, and runs all tests with `-Test`):

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Test
```

To build only the system tray app (and optionally run tests without touching a running CLI binary):

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -TrayOnly
```

Or with CMake:

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
ctest --test-dir build --output-on-failure
```

---

## Quickstart

### Step 0 — Inspect USB Descriptors & WASAPI Endpoints

Works even while Echo-A is still bound to stock `usbaudio2.sys` (reads descriptors directly via Windows USB hub IOCTLs):

```powershell
.\build\echoa_uac2.exe --inspect
```

Optional custom VID/PID (hex):

```powershell
.\build\echoa_uac2.exe --inspect --vid 3302 --pid 12C5
```

### Step 1 — Bind `libusbK (v3.1.0.0)` to `MI_00` Only

Check current driver state (`libusbK`, `WinUSB`, or `usbaudio2`) and VB-Audio Virtual Cable installation:

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\setup_winusb.ps1
```

In **Zadig**:
1. Enable **Options → List All Devices**.
2. Select **`VID_3302 PID_12C5 (Interface 0 / MI_00)`**.
   - **IMPORTANT:** Do **not** select the USB Composite Parent (no `MI_xx`) or `MI_02` / `MI_03` HID interfaces. Keeping HID interfaces untouched preserves hardware controls and Vanguard compatibility.
3. Choose **`libusbK (v3.1.0.0)`** as the target driver and click **Replace Driver**.
   - If you previously bound `WinUSB` to `MI_00`, use Zadig to replace it with **`libusbK (v3.1.0.0)`**.

### Step 2 — Validate Hardware Audio Output (`--test-tone`)

Verify direct `libusbK` isochronous playback with a 440 Hz stereo sine wave at `-12 dBFS`:

```powershell
.\build\echoa_uac2.exe --test-tone --rate 48000 --buffer-ms 16 --urb-ms 2 --freq 440 --gain-db -12
```

Press `Ctrl+C` to stop cleanly.

### Step 3 — Route Live Windows Audio (`--run`)

1. Open Windows Sound settings (`mmsys.cpl`) and set **`CABLE Input (VB-Audio Virtual Cable)`** as your **Default Playback Device** (recommended format: 24-bit, 48000 Hz, 2 channels).
   - If `setup_winusb.ps1` reports `VBAudioVACMME` is already installed but disabled, open `mmsys.cpl` → right-click → **Show Disabled Devices** → **Enable** `CABLE Input` (Playback) and `CABLE Output` (Recording) instead of reinstalling.
2. Start the live bridge:

```powershell
.\build\echoa_uac2.exe --run --input "CABLE Output" --rate 48000 --buffer-ms 16 --urb-ms 2 --volume-db 0
```

Windows volume & mute keys work automatically in `--run` mode: `WindowsVolumeMonitor` tracks the `CABLE Input` (or default playback) endpoint and applies a click-free 10 ms smoothed gain ramp. Pass `--no-volume-sync` to lock output gain at unity (`0 dB`).

Live 1 Hz telemetry reports:
- `fill_ms`: current ring buffer fill level in milliseconds
- `drift_ppm`: PI clock-drift resampler trim in parts-per-million
- `urbs`: completed / submitted ISO URBs
- `iso_err`: USB isochronous packet/URB errors
- `underruns`: combined resampler + ISO underruns
- `max_urb_ms`: peak URB completion latency
- `fb_hz`: decoded UAC2 explicit async feedback rate (when feedback EP is present)
- `vol`: live Windows endpoint volume (`XX%`, `MUTE`, or `fixed` with `--no-volume-sync`)

---

## System Tray GUI (`echoa_uac2_tray.exe`) & Start with Windows

For daily hands-free operation, launch the lightweight native Win32 system tray app (`build\echoa_uac2_tray.exe`, single-instance, zero console window):

```powershell
.\build\echoa_uac2_tray.exe
```

### Tray Features & Right-Click Menu

- **Color-coded status icon**:
  - **Green**: streaming cleanly (`0` ISO errors, `0` underruns)
  - **Amber**: waiting for Echo-A / reconnecting, or recovering from a glitch
  - **Red / Gray**: paused or fatal device error
- **Auto hot-plug & sleep/resume recovery**: automatically pauses on Windows suspend (`PBT_APMSUSPEND`) and reconnects every 2 s when Echo-A is plugged in or resumes (`WM_DEVICECHANGE` / `TaskbarCreated` Explorer-restart safe).
- **Input Cable submenu**: switch live between **`Normal (VB-Cable)`** (`CABLE Output` / `CABLE Input`) and **`Hi-Fi Cable (Bit-Perfect / 384 kHz)`** (`Hi-Fi Cable Output` / `Hi-Fi Cable Input`), with automatic cable detection and per-cable Windows volume sync.
- **Sample Rate submenu**: `Auto (Match Windows)` (queries the active Windows input mix format, e.g. 48 / 96 / 192 / 384 kHz), `48,000 Hz`, `96,000 Hz`, `192,000 Hz`, `384,000 Hz (Hi-Fi)`.
- **Buffer Size submenu**:
  - **`Auto (Adaptive 16-48 ms)` (Default):** Keeps the xHCI USB queue fixed at `24 ms` (`4 ms` URBs, zero USB restarts/cutouts) while seamlessly expanding the SPSC ring target (`16 → 24 → 32 → 48 ms` with a 5 s cooldown) if software underruns occur, then stepping back down one tier after every **5 clean minutes** (`0` CPU penalty, `0` audio dropouts).
  - Fixed modes: `8 ms (Low Latency)`, `16 ms (Balanced)`, `24 ms (High Stability)`, `32 ms (Extra Safe)`, `48 ms (Max Stability)`.
- **Sync Windows Volume** toggle, **Pause / Resume Streaming** toggle, **Start with Windows** toggle, and **Open Log File** (`%LOCALAPPDATA%\EchoAUac2\echoa_tray.log`).
- Persistent settings stored in `%LOCALAPPDATA%\EchoAUac2\config.ini`.

### Register / Unregister Auto-Start via PowerShell

Preview or register `EchoAUac2Tray` in `HKCU:\Software\Microsoft\Windows\CurrentVersion\Run` (and optionally launch immediately):

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\install_startup.ps1 -DryRun
powershell -ExecutionPolicy Bypass -File .\scripts\install_startup.ps1 -LaunchNow
```

Remove auto-start (and optionally stop the running tray app):

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\uninstall_startup.ps1 -StopRunning
```

---

## `--buffer-ms` & `--urb-ms` Tuning

| Profile | Flags | Notes |
| --- | --- | --- |
| **Low latency** | `--buffer-ms 8 --urb-ms 1` | Lowest latency; requires clean USB scheduling / low DPC latency. |
| **Balanced (default)** | `--buffer-ms 16 --urb-ms 2` | Recommended daily setting for gaming & music with zero glitches. |
| **High stability** | `--buffer-ms 24 --urb-ms 2` (or `32`) | Extra headroom under heavy CPU/GPU load or congested USB hubs. |

---

## Rollback to Stock `usbaudio2.sys`

Inspect rollback instructions (dry-run, covers reverting either `libusbK` or `WinUSB` on `MI_00`):

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\rollback_usbaudio2.ps1
```

Or automatically uninstall the `MI_00` `libusbK` / `WinUSB` binding and rescan for inbox `usbaudio2.sys` (run in an **elevated Administrator** PowerShell prompt):

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\rollback_usbaudio2.ps1 -Apply
```
