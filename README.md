# TARS — TinyASR Realtime Speech

Local, offline push-to-talk speech-to-text desktop app for Linux Wayland / Hyprland, written in **Blood** with a native **GTK4 + Cairo + gtk4-layer-shell + GDBus** UI and [`dkaraush/tinyasr`](https://github.com/dkaraush/tinyasr).

No Python runtime, no cloud APIs, and no model files stored in this repository.

## Features

- **Single 2.1 MB native binary** — CLI controller, Unix socket IPC, frameless GTK4/Cairo UI, Wayland layer-shell HUD, HiDPI system tray, synthesized PipeWire chimes, and `libtinyasr` inference in one process.
- **Zero-focus-loss Wayland HUD** — obsidian glass overlay pill on `GTK_LAYER_SHELL_LAYER_OVERLAY` with `KEYBOARD_MODE_NONE` and 30 fps smoothed waveform so dictating never steals focus from your editor or terminal.
- **Built-in TinyASR Model Catalog** — browse and one-click download any of the 38+ official `TelegramMessenger/TinyASR` language packs (`.tzf`), optional paragraph model (`tinypar.tpar`), and Silero VAD (`silero_vad.onnx`) directly into `~/models`.
- **Automatic per-model languages** — languages are read dynamically from the loaded `.tzf` file header (`tinyasr_lang()`), so switching models immediately updates the available language chips (`Auto (All)`, single lock, or any multi-language subset).
- **4-view native interface** (`Ctrl+1..4`, `Esc` to hide to tray):
  - **Dictate** — 52-bar 30 fps smoothed Cairo waveform with live recording glow, dB meter, streaming committed + draft editor, quick language selector, tactile Copy/Paste/Clear.
  - **History** — searchable persistent log (`~/.local/share/tars/history.json`), text-first cards, one-click copy, export to `.txt`.
  - **Transcribe** — batch transcribe `.wav`, `.mp3`, `.m4a`, `.ogg`, `.flac`, `.mp4`, `.webm` via `ffmpeg` streaming into `tinyasr_file_*` (~3 MB RAM even for hour-long audio).
  - **Settings** — model picker + built-in TinyASR catalog downloader (GitHub + Hugging Face mirrors with live progress & cancel), Paragraphs (`.tpar`), Silero VAD (`.onnx`), Quality (`Fast` / `Balanced` / `Accurate`), CPU threads, Battery Saver, dynamic language chips, Custom Words biasing, PipeWire mic selector, chime volume + test, 2×3 HUD position picker + live preview, **Launch at Login** (`systemd --user` + XDG autostart), and output toggles.

## Blood vs Python Prototype Benchmark

Measured on a Linux x86-64 laptop (`en-ru-uk.tzf`, 4 threads, 5 s 16 kHz mono WAV):

| Metric | Python prototype (3 procs) | TARS / Blood (1 proc) | Difference |
|---|---:|---:|---|
| On-disk footprint (`.venv` vs binary) | 110 MB | 2.1 MB | **52× smaller** |
| Background daemon idle RSS | 258.8 MB | 97.2 MB | **2.7× less RAM** |
| Cold CLI load + 5 s WAV wall time | 507 ms | 318 ms | **1.6× faster** |
| Model load (`load_ms`) | 321.1 ms | 272.8 ms | **1.2× faster** |
| CLI WAV transcription (`transcribe_ms`) | 38.3 ms | 7.6 ms | **5.0× faster** |
| CLI peak RSS | 93.1 MB | 73.1 MB | **21% less RAM** |

## Requirements

- Linux with Wayland (`gtk4`, `gtk4-layer-shell`, `glib2`, `cairo`, `pango`)
- PipeWire / PulseAudio tools (`parecord`, `pactl`, `pw-play`), `curl`, `gzip`
- `wl-copy` (and optionally `omarchy-clipboard-paste-text` for auto-paste)
- `ffmpeg` (optional, for the Transcribe File tab)
- [Blood toolchain](https://github.com/blood-lang/blood) `0.0.24`
- Rust `cargo` (only once, to build `vendor/lib/libtinyasr.a`)

## Build

1. Build `libtinyasr.a` and fetch `tinyasr.h` (one-time step):

```bash
./scripts/build-libtinyasr.sh
```

2. Verify and build `tars`:

```bash
blood check
blood lint
blood test --release
blood build -o tars
```

3. Install on `PATH`:

```bash
ln -sf "$(pwd)/tars" ~/.local/bin/tars
```

## Models

This repository does **not** bundle `.tzf`, `.tpar`, or `.onnx` files.

- Open **Settings → Models → Download…** to download any official `TelegramMessenger/TinyASR` language pack, `tinypar.tpar`, or `silero_vad.onnx` straight into `~/models`.
- Or drop any `.tzf` model into `~/models`, `~/.local/share/tars/models`, or `$TARS_MODELS_DIR` and click refresh.

## CLI Usage

```bash
tars                    # Launch UI (or focus running instance)
tars --hidden           # Launch minimized in system tray
tars start|stop|toggle  # Control push-to-talk via Unix socket IPC
tars cancel|show|hide   # Cancel recording or show/hide window
tars preview-hud        # Preview floating overlay HUD for 2s
tars model <file.tzf>   # Switch .tzf model live
tars status|quit        # Print JSON status or shut down daemon
tars bench <wav> [model.tzf] [lang] [threads]
```

## Hyprland Setup

Push-to-talk (`Right Alt`) in `~/.config/hypr/bindings.lua` (Omarchy):

```lua
hl.unbind("ALT + Alt_R")
o.bind_hold(
  "ALT + Alt_R",
  "TARS (hold to talk)",
  "tars start",
  "TARS (stop)",
  "tars stop",
  { ignore_mods = true }
)
```

Centered frameless floating window in `~/.config/hypr/hyprland.lua`:

```lua
o.window("local\\.tars\\.app", {
  float = true,
  center = true,
  size = { 840, 620 },
  ["hyprbars:no_bar"] = true,
})
```

## License

TARS's own source code in this repository is licensed under the **MIT License** — see [LICENSE](LICENSE).

> **Note on upstream engine:** TARS links against [`dkaraush/tinyasr`](https://github.com/dkaraush/tinyasr) (not committed to this repository; built locally via `scripts/build-libtinyasr.sh`), which is licensed under `GPL-3.0-or-later`. Any distributed compiled binary that links `libtinyasr.a` must comply with the GPL-3.0 terms of `tinyasr`.
