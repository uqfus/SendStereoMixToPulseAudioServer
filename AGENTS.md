# AGENTS.md

## Project
- Small single-binary Windows tray utility (`SendStereoMixToPulseAudioServer.exe`) that captures default render loopback audio via WASAPI and streams it to a PulseAudio server via `libpulse-simple`.
- No package manager/build system files; build is a direct MSYS2/UCRT64 GCC command.

## Key files / wiring
- `SendStereoMixToPulseAudioServer.cpp`: almost all app logic (Win32 tray UI, single-instance guard, WASAPI capture loop, PulseAudio client thread, command-line handling).
- `SendStereoMixToPulseAudioServer.h` / `resource.h` / `SendStereoMixToPulseAudioServer.rc`: window/messages/resource IDs and icon resources.
- `AddToAutostart.bat`: adds/removes HKCU Run entry; expects to run from the same folder as the `.exe` and uses sibling `mdns.exe` for the optional mDNS query flow.
- `svg2ico/svg2ico.bat`: icon regeneration script, but it contains hardcoded local ImageMagick paths (`c:/dropbox/bin/convert`).
- `mdns.exe` is a tracked binary used by `AddToAutostart.bat`; the repo does not contain `mdns.c`.

## Build / verify (source of truth: `README.md`, `.github/workflows/build.yml`)
- Use MSYS2 `UCRT64` shell/tools. CI installs: `mingw-w64-ucrt-x86_64-gcc`, `mingw-w64-ucrt-x86_64-binutils`, `mingw-w64-ucrt-x86_64-pulseaudio`.
- Compile:
  - `windres.exe SendStereoMixToPulseAudioServer.rc SendStereoMixToPulseAudioServer.rc.o`
  - `gcc -mwindows -municode -O3 SendStereoMixToPulseAudioServer.cpp SendStereoMixToPulseAudioServer.rc.o -l:libavrt.a -l:libmfplat.a -l:libole32.a -llibpulse-simple -llibpulse -o SendStereoMixToPulseAudioServer.exe`
  - `strip.exe -s SendStereoMixToPulseAudioServer.exe` (README uses `strip.exe SendStereoMixToPulseAudioServer.exe`)
- There are no automated tests/lint/typecheck targets in the repo; build is the primary verification.

## Packaging / release
- CI (`.github/workflows/build.yml`, tag push `v*`) builds on `windows-latest` with `msys2/setup-msys2`, copies `SendStereoMixToPulseAudioServer.exe`, required UCRT64 DLLs (`ldd ... | grep ucrt64`), `AddToAutostart.bat`, and `mdns.exe` into `pkg/`, zips to `SendStereoMixToPulseAudioServer.zip`, uploads artifact, and attaches zip to the GitHub release.

## Behavior / gotchas
- Runtime CLI is positional and required: `SendStereoMixToPulseAudioServer.exe <server-name-or-ip>`. Missing arg shows a MessageBox and exits.
- App is single-instance (checks existing window class `SendStereoMixToPulseAudioServer`).
- Audio format is fixed in code (48kHz, stereo, 16-bit PCM) and uses shared loopback capture with event callbacks.
- Streaming runs on a worker thread; tray menu toggles start/stop and exit waits for thread shutdown.
- `AddToAutostart.bat` pings the server once before writing the Run key and can query `_pulse-server._tcp.local.` via `mdns.exe` when showing help.
- When changing packaging/runtime files, keep CI's collected file list (`AddToAutostart.bat`, `mdns.exe`, DLL copy logic) in sync.
