# Project Memory & Rules

> **History Note:** Full historical task logs are archived in `PROJECT_TIMELINE.md` (not auto-loaded into context; read only for specific lookup or long-term recall).

## Goal
- Build and maintain a Vanguard-safe, pure user-mode Windows USB Audio Class 2.0 (UAC2) bridge (`echoa_uac2.exe`) for the Moondrop Echo-A (`VID_3302&PID_12C5`) using inbox `WinUSB`, WASAPI capture, a lock-free SPSC ring buffer, and a PI Hermite cubic clock-drift resampler to eliminate USB audio popping under high GPU/DPC load.

## Current State & Next Steps
- **Status:** Implemented **Seamless Adaptive SPSC Ring Buffering** (`AdaptiveBufferController` + lock-free `DriftResampler::set_target_fill_frames`, expanding `16 -> 24 -> 32 -> 48 ms` on underruns and stepping back down after 5 clean minutes with fixed `24 ms / 4 ms` xHCI USB queue), added `--adaptive` CLI flag, added `.gitignore` + MIT `LICENSE`, and updated `README.md` for public GitHub release (`Window-Anti-Pop-Adaptive-DAC-Driver`).
- **Active Requests & TODOs:**
  - [x] Verify full build (`build.ps1 -Test`) across all 5 targets, relaunch `echoa_uac2_tray.exe`, commit, and push to `Biribiribzzt/Window-Anti-Pop-Adaptive-DAC-Driver`.

## Key Files / Project Map
- `include/uac2_descriptors.hpp`, `src/uac2_descriptors.cpp` — UAC2 descriptor parser & Windows USB hub IOCTL descriptor inspector (`echoa::parse_uac2_config_descriptor`, `echoa::inspect_usb_device_descriptors`).
- `include/winusb_uac2.hpp`, `src/winusb_uac2.cpp` — WinUSB/`libusbK` UAC2 control plane & deep overlapped Isochronous streamer (`echoa::WinUsbUac2Streamer`).
- `include/spsc_ring.hpp` — Lock-free power-of-two SPSC ring buffer (`echoa::SpscRing<T>`).
- `include/drift_resampler.hpp`, `src/drift_resampler.cpp` — 4-point Hermite cubic PI clock-drift resampler & PCM packer (`echoa::DriftResampler`, `echoa::pack_pcm`).
- `include/wasapi_capture.hpp`, `src/wasapi_capture.cpp` — MMCSS `"Pro Audio"` WASAPI endpoint capture/loopback, sample-rate query, and Windows endpoint volume monitor (`echoa::WasapiCapture`, `echoa::WindowsVolumeMonitor`).
- `include/tray_config.hpp`, `src/tray_config.cpp`, `src/tray_main.cpp` — Console-free Windows System Tray app, persistent `%LOCALAPPDATA%\EchoAUac2\config.ini`, rolling log, and `HKCU\...\Run` startup toggle.
- `src/main.cpp` — CLI (`--inspect`, `--test-tone`, `--run`, `--help`).
- `build.ps1`, `CMakeLists.txt` — PowerShell 5.1 MinGW-w64 build/test script and CMake configuration.
- `scripts/setup_winusb.ps1`, `scripts/rollback_usbaudio2.ps1`, `scripts/install_startup.ps1`, `scripts/uninstall_startup.ps1`, `README.md` — Driver onboarding, rollback, Windows startup helpers, and usage guide.
- `tests/test_uac2_descriptors.cpp`, `tests/test_audio_dsp.cpp`, `tests/test_tray_config.cpp` — Standalone unit tests.

## Frequent Processes
- Build & run all unit tests: `powershell -ExecutionPolicy Bypass -File .\build.ps1 -Test`
- Compiler: `C:\Strawberry\c\bin\g++.exe -std=c++20 -O2 -Wall -Wextra -Iinclude` (links `-lwinusb -lsetupapi -lole32 -lavrt -luuid`)
- Live inspection: `.\build\echoa_uac2.exe --inspect`

## Additional Rules & Key Decisions
- Keep `usb-core` headers (`uac2_descriptors.hpp`, `winusb_uac2.hpp`) free of any dependency on `audio-dsp` headers.
- Moondrop Echo-A live UAC2 descriptors: `AC_iface=0`, `ClockSource=30`, `FeatureUnit=16`, `AS_iface=1`, `ep_out=0x07`, `bInterval=1`, `sync=Adaptive`, Alt 1/2/3 `max_pkt=248/372/496` (384 kHz max). Use `libusbK` (`UsbK_IsoWritePipe` + per-microframe `KISO_PACKET`) rather than `WinUSB` so 48 kHz sends exact 48 B / 36 B microframe payloads.
- Bind `libusbK` **only** to `USB\VID_3302&PID_12C5&MI_00`; leave `usbccgp` composite parent, `MI_02`/`MI_03` HID interfaces, and Secure Boot / Riot Vanguard (`vgk.sys`) untouched.
- PowerShell scripts must remain Windows PowerShell 5.1 compatible (no `&&` or `||`).

## Recent Timeline (Latest 5–10 Tasks)
- `2026-12-06` | Implemented seamless Adaptive SPSC Ring (`16->24->32->48 ms`) & prepared GitHub release | Added `AdaptiveBufferController` & lock-free target fill updates in [drift_resampler.hpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/include/drift_resampler.hpp) / [drift_resampler.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/drift_resampler.cpp), integrated into [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp) & [main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/main.cpp), added `.gitignore` & MIT `LICENSE`.
- `2026-12-06` | Hardened real-time scheduling & added `USBD_STATUS` diagnostics | Added `HIGH_PRIORITY_CLASS`, 2x startup ring pre-fill, 4 ms URB batching at >=24 ms, `48 ms` menu option, and `last_urb_status`/`last_pkt_status`/`last_win32_err` logging in [winusb_uac2.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/winusb_uac2.cpp) and [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp).
- `2026-12-06` | Fixed sticky `Streaming (glitches)` indicator in tray app | Updated [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp) to ignore 1 s startup warm-up, recover to Green after 5 s glitch-free, and log `cap_rate`.
- `2026-12-06` | Added Normal / Hi-Fi Cable tray switcher & 384 kHz support | Added `Input Cable` submenu (`CABLE Output` vs `Hi-Fi Cable Output`) and `384,000 Hz` in [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp) and disambiguated `CABLE` vs `Hi-Fi` matching in [wasapi_capture.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/wasapi_capture.cpp).
- `2026-12-05` | Built Phase 2 tray app (`echoa_uac2_tray.exe`) & enabled Windows startup | Added [tray_config.hpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/include/tray_config.hpp), [tray_main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/tray_main.cpp), `query_device_sample_rate`, USB disconnect/sleep hardening, and [install_startup.ps1](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/scripts/install_startup.ps1); 0 warnings, all unit tests & `--self-test` passed, `EchoAUac2Tray` Run key installed.
- `2026-12-05` | Added live Windows volume & mute sync (`WindowsVolumeMonitor`) | Implemented 25 ms `IAudioEndpointVolume` tracking on `CABLE Input` + 10 ms smoothed float gain ramp in [wasapi_capture.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/wasapi_capture.cpp) and [main.cpp](file:///C:/Users/inter/.gemini/antigravity/scratch/echoa-uac2-driver/src/main.cpp); 0 warnings, all tests passed (pending relink of `build\echoa_uac2.exe` after user stops PID 5720).
- `2026-12-05` | Added WHQL `libusbK` backend & fixed `usbccgp` fallback bug | Updated `winusb_uac2`, `setup_winusb.ps1`, `rollback_usbaudio2.ps1`, `README.md`; verified 0 warnings, all unit tests & live `--inspect`/`--test-tone` checks passing.
- `2026-12-05` | Built & verified Path A WinUSB UAC2 driver MVP via swarm | Compiled `echoa_uac2.exe`, `test_uac2_descriptors.exe`, `test_audio_dsp.exe` with 0 warnings; all unit & CLI smoke tests passed.
