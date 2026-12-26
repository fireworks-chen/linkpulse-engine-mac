# linkpulse-engine-mac

De-shelled, headless **Apple Silicon (`arm64`, macOS 15.0+ / 25+)** streaming engine for [LinkPulse](https://github.com/fireworks-chen/linkpulse), based on [LizardByte/Sunshine](https://github.com/LizardByte/Sunshine) (`GPL-3.0-only`).

## What Changed vs Upstream Sunshine

Built as a single standalone `arm64` Mach-O executable (`linkpulse-mac-engine`) with **zero `/opt/homebrew` or `/usr/local` dylib dependencies**:

1. `01-strip-tray-webui-broker-updates`: Removes Qt6 system tray, Vite/NPM Web UI (`assets/web`), auto-updater, UPnP, and closed-source `VirtualHIDBroker.app` (`gamepad_driver = "none"`, `controller = false`); defaults `enable_discovery = false` (no `_nvstream._tcp` mDNS broadcast).
2. `02-apple-silicon-sck-vt-tap-only`: Apple Silicon (`arm64`) ScreenCaptureKit + native VideoToolbox (`vt_encoder.mm`) + Core Audio Process Tap only; strips AVFoundation video/mic, BlackHole, and CPU software encoding; gracefully enters A4 muted keep-alive (`audio_degraded = true`) if Process Tap fails so video never blocks.
3. `03-disable-autostart-prompts-and-paths`: Removes startup privacy prompts, startup audio tap probes, and `fork+execv` self-restart; non-blocking `platf::init()`; stores state in `LINKPULSE_ENGINE_DATA_DIR` (default `~/Library/Application Support/io.linkpulse.desktop/host/`).
4. `04-ports-parent-watchdog-and-applist`: Uses LinkPulse base port `48189` (HTTPS `48184`, HTTP `48189`, Video `48198`, Control `48199`, Audio `48200`, RTSP `48210`), built-in `Desktop`-only `apps.json`, and `kqueue(EVFILT_PROC, NOTE_EXIT)` parent-death watchdog (<= 200ms self-destruct).
5. `05-loopback-bearer-ipc-otp-and-viewonly`: Replaces Web UI server with pure loopback HTTP (`127.0.0.1:0`) + `Authorization: Bearer <LINKPULSE_CORE_TOKEN>`, stdout `LINKPULSE_CORE_READY` JSON handshake with `spki_sha256`, Apollo-compatible 180s OTP (`otpauth`), live `view_only_enforced` input gating, and `/internal/*` management endpoints.
6. `06-ci-arm64-static-verify`: GitHub Actions `macos-15` (`arm64`) static build, `otool -L` assertion, headless smoke tests (including parent-death watchdog), and release packaging.

## License

Licensed under **GPL-3.0-only**. See [LICENSE](LICENSE) and [NOTICE](NOTICE) for full upstream LizardByte/Sunshine license and third-party attributions.
