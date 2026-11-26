# Lazer Hitsound ASIO

Standalone ASIO output for gameplay hitsounds on reviewed osu!lazer / Tachyon audio implementations. Music and UI effects keep the game's native output.

**[Download the Windows x64 portable release](https://github.com/comgrat/Lazer-Hitsound-ASIO/releases/latest)** · [五語使用說明 / Five-language guide](docs/USAGE.md) · [Build](docs/BUILD.md) · [Verification](docs/VERIFICATION.md)

本项目基于 [Mother-Ship/osu-lazer-External-ASIO-Sound](https://github.com/Mother-Ship/osu-lazer-External-ASIO-Sound) 修改；更早上游为 [XTXTMTXTX/osu-External-ASIO-Sound](https://github.com/XTXTMTXTX/osu-External-ASIO-Sound)。由 comgrat 独立维护，非上游官方发布。保留原作者署名和提交历史。

This fork is based on Mother-Ship's lazer adaptation and XTXTMTXTX's original project. It is independently maintained by **comgrat** and is not an official upstream release. See [AUTHORS](AUTHORS.md) and [third-party notices](THIRD_PARTY_NOTICES.md). **No project-wide license has been established**; [LICENSE](LICENSE) records the unresolved upstream and FMOD permissions.

## 使用 / Quick start

1. 从上面的 **Releases** 下载 ZIP 并完整解压；GitHub 的“Source code”压缩包是源码，不是可运行程序。
2. **现代独立客户端（推荐）**：直接运行 `asio_webui.exe`（或 `Start-WebUI.cmd`），零外部运行依赖、常驻系统托盘，自动以独立应用窗口（Edge/Chrome App 模式，回退默认浏览器）打开控制面板。可在界面内一站式完成 5 语言切换、ASIO 驱动枚举与静默校验、左右声道试听、独立监听附加、0.5 秒热更新 ASIO 音量、三层音频契约检查及日志诊断。
3. **传统 CLI 入口（完全保留）**：打开 `config.exe` 选择语言及 ASIO 驱动并保存，再运行 `osu!asio_sound.exe` 保持等待窗口并照常启动游戏；可用 `Change-Language.cmd` 切换语言。

Download the portable ZIP and extract the entire folder. For the standalone desktop WebUI client (zero external runtime dependencies, system tray + app-mode window), run `asio_webui.exe` (or `Start-WebUI.cmd`). All classic CLI entry points (`config.exe`, `osu!asio_sound.exe`, `Test-ASIO-Device.cmd`, `Change-Language.cmd`) remain fully compatible and share `config.ini`, `language.ini`, and `logs/`.

Five languages are integrated into the same application: **简体中文 · 繁體中文 · English · Français · Español**.

## Behavior

- Routes identified gameplay hitsounds through the external FMOD ASIO backend, suppressing their corresponding native channels after successful takeover. BGM and UI effects remain native.
- On the reviewed implementations, the in-game Hitsound slider at **0% still allows ASIO hitsounds**. Metadata inspection of Game2026.1115 confirms that HitsoundVolume binds GameplayMixer.Volume, which the bridge excludes from the external gain; the binding and setting value are checked by the contract. This does not establish every future client's slider behavior. Set `Output Volume` in this tool's `config.ini` to control ASIO volume; **0 mutes ASIO**. Saving updates the volume in about 0.5 seconds.
- Preserves beatmap/sample gain, pan, playback rate and legitimate layered hitsounds. Layered sounds are not deduplicated by sample name or a time window.
- Detects normally launched clients without copying or starting the game. Exiting the game releases the ASIO device, and the tool keeps waiting for the next client.
- Supports renamed outer tool folders and paths containing spaces or Chinese text. Keep the internal file names, `managed` and `locales` folders intact.
- Diagnostic file/console writes run in the background so a slow log sink cannot serialize hit layers. Debug Log keeps periodic summaries; an additional `playback-trace.enabled` marker opts into per-event traces. New logs identify their UTF-8 encoding.
- Temporary lease expiry latches external audio off, stops old voices, restores native ownership and reloads samples before new playback lifetimes can use ASIO again. Queue/state loss remains fail-closed; failed restarts cannot silently regain external ownership.
- The backend wakes on queued events, and optional QPC diagnostics report enqueue-to-handler delay. Loop voice loss fails over only the affected playback lifetime; retired-generation history is bounded while stale PLAY events remain rejected.

Clean defaults are **16 samples / Driver ID 0 / 48000 Hz / Output Volume 50 / Debug Log 0 / Contract Mode 1 (Adaptive)**. Driver 0 is an initial value; select your own device before use. Language preferences are saved separately in `language.ini`. Changing driver, buffer or sample rate requires restarting the game.

## Compatibility and limits

Reviewed references are .NET 10 Game `2026.1026.0-tachyon` / `2026.1110.0-tachyon` and Framework `2026.1019.0` / `2026.1030.0`. Version 1.2.1 retains [three-tier contract validation](docs/AUDIO_CONTRACT.md). Both modes require structural signatures and critical semantic projections. Default `Contract Mode = 1` (Adaptive) permits unreviewed exact-hash drift only after these checks pass and displays `[Compat/Adaptive]`. `Contract Mode = 0` (Strict) additionally requires an exact reviewed Game/Framework pair. `[Verified Contract]` identifies an exact match. Old five-field INIs default to Adaptive; restart the game after changing mode. A later client date/version alone does not establish compatibility.

This tool injects a native hook and installs runtime adapters in the game process. Understand the client's rules before use; this project makes no account-safety guarantee. It does not overwrite the game client, account configuration or beatmap database.

When the tool exits or fails, hitsounds fall back to the game's native output. If the game's Hitsound volume is 0%, that fallback is silent. A local channel adaptation error now rejects only that channel; contract/installation failures still disable external output globally.

Restart the game before reattaching after closing the tool. Multiple clients are handled one at a time. A loop already playing before attachment may require re-entering the beatmap. Software buffer duration is not a measured end-to-end latency.

## Source and development

Windows x64, MSVC C++17, Windows SDK and .NET 10 SDK are required to build. Run `Build.ps1` from an x64 Visual Studio developer shell, then export a clean portable package with `distribution/Build-Share.ps1`. See [build instructions](docs/BUILD.md), [CI results](https://github.com/comgrat/Lazer-Hitsound-ASIO/actions) and the [maintenance decisions and recovery plan](docs/MAINTENANCE.md). Report reproducible problems through [Issues](https://github.com/comgrat/Lazer-Hitsound-ASIO/issues).

User logs, device markers, language preferences, game files and development investigation reports are not included in this repository's new working tree or portable releases. The original upstream history is retained.
