# Project Memory & Rules

> **History Note:** Full historical task logs are archived in `PROJECT_TIMELINE.md` (not auto-loaded into context; read only for specific lookup or long-term recall).

## Goal
- Build and maintain a Vanguard-safe, Secure Boot compatible, pure user-mode Windows USB Audio Class 2.0 (UAC2) adaptive audio bridge & configurator (`antipop_dac_configurator.exe`, `antipop_dac_tray.exe`, `antipop_dac_cli.exe`) supporting any UAC2 USB DAC via WHQL `libusbK`/`WinUSB`, WASAPI capture (VB-Cable / Hi-Fi Cable), lock-free adaptive SPSC ring buffering, and PI Hermite cubic clock-drift resampling.

## Current State & Next Steps
- **Status:** Prepared **`v1.1.0`** release pipeline with fixed `wdi-simple.exe` build (`WdfCoInstaller01009.dll` detection & `embedder_files.h` patch), Win32 `VS_VERSION_INFO 1.1.0.0`, per-machine Inno Setup `.exe` installer, per-machine WiX v5 `.msi` installer (`installer/AntiPopDac.wxs`), portable `.zip`, and automated GitHub Actions release publishing.
- **Active Requests & TODOs:**
  - [x] Verify `build.ps1 -Clean -Test`, `build_wdi_simple.ps1`, and `package_release.ps1` locally, push `main` and watch CI green, then tag & publish `v1.1.0` with `.exe`, `.msi`, and `.zip` assets.

## Key Files / Project Map
- `include/uac2_descriptors.hpp`, `src/uac2_descriptors.cpp` — UAC2 descriptor parser, USB hub IOCTL inspector, and universal `discover_uac2_devices()` enumerator.
- `include/winusb_uac2.hpp`, `src/winusb_uac2.cpp` — WHQL `libusbK`/`WinUSB` UAC2 control plane & deep overlapped Isochronous streamer (`mi = -1` auto or explicit `MI_xx`).
- `include/driver_manager.hpp`, `src/driver_manager.cpp` — UAC-elevated WHQL `libusbK` binding (`wdi-simple.exe` + `WinHTTP` Zadig fallback) & `usbaudio2.sys` rollback (`pnputil`).
- `include/cable_health.hpp`, `src/cable_health.cpp` — VB-Cable / Hi-Fi Cable active/disabled endpoint & sample-rate health inspector plus `.zip`/`.exe` installer launcher.
- `include/spsc_ring.hpp`, `include/drift_resampler.hpp`, `src/drift_resampler.cpp` — Lock-free SPSC ring, PI Hermite cubic drift resampler, `AdaptiveBufferController`, and PCM packer.
- `include/wasapi_capture.hpp`, `src/wasapi_capture.cpp` — MMCSS `"Pro Audio"` WASAPI capture/loopback, sample-rate query, and Windows volume monitor.
- `include/tray_config.hpp`, `src/tray_config.cpp` — Multi-DAC INI config (`%LOCALAPPDATA%\AntiPopDac\config.ini`), `EchoAUac2` migration, rolling log, and `HKCU\...\Run\AntiPopDacTray`.
- `src/configurator_main.cpp`, `resources/app.rc`, `resources/common_controls.manifest` — Equalizer APO-style Win32 DPI-aware Configurator GUI (`antipop_dac_configurator.exe`).
- `src/tray_main.cpp`, `src/main.cpp` — Multi-DAC system tray bridge (`antipop_dac_tray.exe`) with IPC reload/USB-release and CLI (`antipop_dac_cli.exe`).
- `build.ps1`, `CMakeLists.txt`, `installer/AntiPopDacSetup.iss`, `installer/AntiPopDac.wxs`, `installer/LICENSE.rtf`, `scripts/*`, `.github/workflows/release.yml`, `README.md` — Build, `.exe`/`.msi`/`.zip` installers, packaging, CI/CD release, and general-user docs.
- `tests/test_uac2_descriptors.cpp`, `tests/test_audio_dsp.cpp`, `tests/test_tray_config.cpp` — Unit test suites.

## Frequent Processes
- Build & run all unit/self tests: `powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clean -Test`
- Package release ZIP (and Setup EXE / MSI if Inno Setup 6 & WiX v5 installed): `powershell -ExecutionPolicy Bypass -File .\scripts\package_release.ps1 -Version 1.1.0`
- Compiler: `C:\Strawberry\c\bin\g++.exe -std=c++20 -O2 -Wall -Wextra -Iinclude` + `windres.exe`
- Live DAC discovery & inspection: `.\build\antipop_dac_cli.exe --list-dacs` and `.\build\antipop_dac_cli.exe --inspect`

## Additional Rules & Key Decisions
- Keep `usb-core` headers (`uac2_descriptors.hpp`, `winusb_uac2.hpp`, `driver_manager.hpp`) free of dependencies on `audio-dsp` (`wasapi_capture.hpp`, `drift_resampler.hpp`).
- Bind `libusbK` **strictly** to the UAC2 audio interface (`MI_xx` on composite DACs, or `Single` on non-composite DACs); never touch `usbccgp`, HID interfaces, or Secure Boot / Riot Vanguard (`vgk.sys`).
- Always define `_WIN32_WINNT 0x0A00` / `_WIN32_IE 0x0A00` (and `UNICODE`/`_UNICODE` when using Unicode CommCtrl macros) before Win32 headers under MinGW-w64.
- PowerShell scripts must remain Windows PowerShell 5.1 compatible (no `&&` or `||`).

## Recent Timeline (Latest 5–10 Tasks)
- `2026-12-06` | Released v1.1.0 `.exe` + `.msi` + `.zip` installers & fixed `wdi-simple.exe` build | Fixed `WdfCoInstaller01009.dll` detection & `embedder_files.h` patch in [build_wdi_simple.ps1](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/scripts/build_wdi_simple.ps1), added WiX v5 [AntiPopDac.wxs](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/installer/AntiPopDac.wxs), updated per-machine [AntiPopDacSetup.iss](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/installer/AntiPopDacSetup.iss) & [release.yml](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/.github/workflows/release.yml), bumped `1.1.0` metadata in [app.rc](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/resources/app.rc) & [CMakeLists.txt](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/CMakeLists.txt).
- `2026-12-06` | Built Universal UAC2 Configurator, Multi-DAC Tray/CLI, Installers, CI & README | Added [driver_manager.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/driver_manager.cpp), [cable_health.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/cable_health.cpp), [configurator_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/configurator_main.cpp), multi-DAC discovery/profiles/migration, installers, CI workflow, and revamped [README.md](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/README.md); verified 0 warnings, all 5 test suites passing, live Echo-A `libusbK` streaming after automatic `EchoAUac2` migration, and portable ZIP build.
- `2026-12-06` | Implemented seamless Adaptive SPSC Ring (`16->24->32->48 ms`) & prepared GitHub release | Added `AdaptiveBufferController` & lock-free target fill updates in [drift_resampler.hpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/include/drift_resampler.hpp) / [drift_resampler.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/drift_resampler.cpp), integrated into [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp) & [main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/main.cpp), added `.gitignore` & MIT `LICENSE`.
- `2026-12-06` | Hardened real-time scheduling & added `USBD_STATUS` diagnostics | Added `HIGH_PRIORITY_CLASS`, 2x startup ring pre-fill, 4 ms URB batching at >=24 ms, `48 ms` menu option, and `last_urb_status`/`last_pkt_status`/`last_win32_err` logging in [winusb_uac2.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/winusb_uac2.cpp) and [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp).
- `2026-12-06` | Fixed sticky `Streaming (glitches)` indicator in tray app | Updated [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp) to ignore 1 s startup warm-up, recover to Green after 5 s glitch-free, and log `cap_rate`.
- `2026-12-06` | Added Normal / Hi-Fi Cable tray switcher & 384 kHz support | Added `Input Cable` submenu (`CABLE Output` vs `Hi-Fi Cable Output`) and `384,000 Hz` in [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp) and disambiguated `CABLE` vs `Hi-Fi` matching in [wasapi_capture.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/wasapi_capture.cpp).
- `2026-12-05` | Built Phase 2 tray app (`echoa_uac2_tray.exe`) & enabled Windows startup | Added [tray_config.hpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/include/tray_config.hpp), [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp), `query_device_sample_rate`, USB disconnect/sleep hardening, and [install_startup.ps1](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/scripts/install_startup.ps1).
- `2026-12-05` | Added live Windows volume & mute sync (`WindowsVolumeMonitor`) | Implemented 25 ms `IAudioEndpointVolume` tracking on `CABLE Input` + 10 ms smoothed float gain ramp in [wasapi_capture.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/wasapi_capture.cpp) and [main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/main.cpp).
- `2026-12-05` | Added WHQL `libusbK` backend & fixed `usbccgp` fallback bug | Updated `winusb_uac2`, `setup_winusb.ps1`, `rollback_usbaudio2.ps1`, `README.md`.
- `2026-12-05` | Built & verified Path A WinUSB UAC2 driver MVP via swarm | Compiled MVP binaries with 0 warnings; all unit & CLI smoke tests passed.
