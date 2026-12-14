<div align="center">

<img src="assets/banner-anispaper.svg" alt="AnisPaper banner" width="100%" />

# ★ AnisPaper ★

**"You just watch. The desktop performs itself."**

**Crash-isolated live wallpapers for KDE Plasma 6** — heavy Scene & Video engines run outside `plasmashell`,
streaming frames straight through shared memory in RAM so a misbehaving wallpaper never takes your desktop down.

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-FFD000?style=flat-square&labelColor=111319)](LICENSE)
[![Plasma 6](https://img.shields.io/badge/KDE_Plasma-6_Wayland-FFD000?style=flat-square&labelColor=111319)](#status)
[![Memory](https://img.shields.io/badge/RAM-~160_MiB_PSS_(90_MiB_gaming)-FFD000?style=flat-square&labelColor=111319)](#measured-footprint)
[![GPUs](https://img.shields.io/badge/Tested-AMD_%26_NVIDIA-FFD000?style=flat-square&labelColor=111319)](#tested-on)

[Demo](#demo) · [Highlights](#highlights) · [Architecture](#architecture) · [Benchmarks](#measured-footprint) · [Install](#install) · [Roadmap](#roadmap) · [Releases](https://github.com/NixaXI/AnisPaper/releases) · [Known issues](docs/known-issues.md)

</div>

---

## Demo

<div align="center">

<img src="assets/anispaper-demo.gif"
     alt="AnisPaper Starlight running live NIKKE Anis wallpapers on KDE Plasma 6 Wayland"
     width="900" />

*Live 4K 60 FPS wallpapers managed from the **Anis Starlight** control room on KDE Plasma 6 Wayland.*

</div>

---

## Highlights

- **Crash-isolated by design:** Scene, Video, and Web engines run in separate child processes behind a watchdog (`1s / 3s / 9s` backoff → automatic static `safe-mode`). `plasmashell` stays untouched.
- **Native FFmpeg + VA-API video engine:** Zero-Qt, zero-OpenGL, zero-`libmpv` `anis-paper-video-engine` with hardware decode & VPP scaling.
- **Direct RAM shared-memory bridge (`--bridge-shm`):** Engines publish straight into `/dev/shm/anispaper-<OUTPUT>` (`tmpfs` in RAM — **0 bytes written to SSD**, `16 MiB` total for two 1080p monitors, zero intermediate copies in the daemon).
- **Per-output occlusion pause (KWin 6):** Pauses only the monitor covered by a maximized, tiled, or fullscreen window while your other screen keeps animating.
- **Evidence-based Gaming Mode + VRAM eviction:** Detects running Steam/Proton/custom-blacklisted games, pauses immediately, and cleanly unloads `anis-paper-scene-engine` after 8 s — returning **~167 MiB VRAM + ~80 MiB RAM** to your game while keeping the frozen wallpaper frame on screen.
- **Lazy Scene Audio:** Opens zero PipeWire/SDL threads while muted (`volume = 0`) or paused; activates on the fly if you turn volume up.
- **Native KDE System Monitor integration:** Installed as `app-org.anispaper.ui.service` (`Alias=anispaper.service`), grouping `anis-paperd` and all renderer engines under **AnisPaper** with the `anis-star` icon and real CPU / RAM / GPU usage.

---

## Architecture

| Component | Role |
| --- | --- |
| **`anis-paper-ui`** | **Anis Starlight** Qt6 control room (no Electron) |
| **`anis-paperd`** | Session daemon, Steam Workshop catalog, monitor mapping, watchdog, Gaming Mode |
| **`anis-paper-video-engine`** | Native FFmpeg + VA-API video renderer (isolated process) |
| **`anis-paper-scene-engine`** | Offscreen Wallpaper Engine Scene renderer (`linux-wallpaperengine`, isolated process) |
| **`anis-paper-web-engine`** | Isolated Qt WebEngine child (experimental) |
| **`AnisPaper Frame`** | Thin Plasma 6 wallpaper plugin reading frames from `/dev/shm/anispaper-<OUTPUT>` |
| **KWin occlusion script** | Reports per-output covered screens to the daemon over D-Bus |

```text
Wallpaper Engine Scene / Native FFmpeg+VA-API Video
                       ↓
         isolated renderer child process
                       ↓  (direct write, 0 SSD I/O)
      /dev/shm/anispaper-<OUTPUT>  (tmpfs RAM)
                       ↓
         AnisPaper Frame → KDE Plasma 6
```

---

## Measured Footprint

Measured on dual **1920×1080 @ 60 Hz** outputs (`DP-1` native Scene + `HDMI-A-1` Video) on **Ryzen 7 5700G + AMD RX 6600**:

| State | Total RAM (PSS) | Swap | `/dev/shm` (RAM) | Scene VRAM | Engine CPU |
| --- | :---: | :---: | :---: | :---: | :---: |
| **Dual-monitor paused (covered)** | **~159–164 MiB** | **0 B** | **16 MiB** | ~167 MiB | **0.0%** |
| **Gaming Mode (scene evicted)** | **~90 MiB** | **0 B** | **16 MiB** | **0 MiB** | **0.0%** |
| **Active Scene (1080p)** | ~160–230 MiB | 0 B | 16 MiB | ~167 MiB | ~58–60 FPS |

- **Full-workshop sweep (312 local Scene items):** 306 animated, 6 static fallbacks, 0 daemon crashes — see [docs/known-issues.md](docs/known-issues.md).
- **Audio threads when muted:** `0` (lazy SDL audio).

---

## Status

| Feature | Status |
| --- | --- |
| KDE Plasma 6 / Wayland | **Working** |
| Multi-monitor (per-output wallpapers & occlusion pause) | **Working** |
| **Video** wallpapers (native FFmpeg / VA-API) | **Working** |
| Wallpaper Engine **Scene** wallpapers | **Working** (experimental) |
| Steam Workshop discovery (multi-library) | **Working** |
| Gaming Mode + automatic Scene VRAM eviction | **Working** |
| KDE System Monitor app grouping (`AnisPaper`) | **Working** |
| KDE Plasma 6 / X11 | Experimental |
| **Web** wallpapers on desktop | Experimental / catalog-only — see [known issues](docs/known-issues.md) |
| **Hyprland / Sway / Niri** (`wlr-layer-shell`) | Planned — see [Roadmap](#roadmap) |

> AnisPaper does **not** ship Steam Workshop content or Wallpaper Engine proprietary assets. You need your own Steam + Wallpaper Engine installation for Workshop Scene items.

### Tested on
- **AMD:** Nobara / Fedora & CachyOS, KDE Plasma 6.8 Wayland, Ryzen 7 5700G, Radeon RX 6600, 32 GB RAM, dual 1080p (`DP-1` + `HDMI-A-1`).
- **NVIDIA:** CachyOS, KDE Plasma 6.8.2 Wayland, RTX 5070, dual 1080p (community-tested via [#7](https://github.com/NixaXI/AnisPaper/pull/7)).
- Not yet stress-tested: 10+ Plasma Activities at once, Intel Arc GPUs, 4K outputs. Reports welcome!

### Honest Limitations
- **One wallpaper per output across Plasma Activities:** Per-Activity switching is future work ([#4](https://github.com/NixaXI/AnisPaper/issues/4)).
- **Web wallpapers** remain catalog-only on the desktop; Scene and Video are the supported types.
- **Experimental software:** Expect occasional Workshop Scene shader quirks — report them with distro, Plasma version, GPU/driver, outputs, wallpaper ID, and journal logs.

---

## Install

### Quick install (Arch/CachyOS, Fedora/Nobara, Debian/Ubuntu, openSUSE)

```bash
git clone https://github.com/NixaXI/AnisPaper.git
cd AnisPaper
./scripts/install.sh
```

The script installs dependencies, compiles in Release mode, installs cleanly under `~/.local` (no `sudo` for the install step), and enables `app-org.anispaper.ui.service`.

<details>
<summary><b>Manual build from source (Arch / CachyOS)</b></summary>

```bash
sudo pacman -S --needed \
  base-devel cmake pkgconf \
  qt6-base qt6-declarative qt6-webengine \
  kauth wayland \
  mpv libva libjpeg-turbo \
  mesa glew freeglut \
  sdl2 lz4 ffmpeg libpulse freetype2 dbus \
  libx11 libxrandr libxinerama libxcursor libxi libxxf86vm

git clone https://github.com/NixaXI/AnisPaper.git
cd AnisPaper

cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local"

cmake --build build -j"$(nproc)"
cmake --install build
```

</details>

### Start the daemon

```bash
systemctl --user daemon-reload
systemctl --user enable --now app-org.anispaper.ui.service
systemctl --user status anispaper.service
```

The user unit is named `app-org.anispaper.ui.service` (with `Alias=anispaper.service`) so KDE Plasma System Monitor groups `anis-paperd` and its renderer engines under **AnisPaper** with the `anis-star` icon.

Live logs:

```bash
journalctl --user -u anispaper.service -f
```

### Use it

1. Open **AnisPaper** from the application menu, or run `anis-paper-ui`.
2. Right-click your desktop → **Desktop and Wallpaper** → Wallpaper Type → **AnisPaper Frame**.
3. Pick any Video or Scene wallpaper in **AnisPaper** and hit **★ SHINE**.

---

## Steam / Wallpaper Engine

AnisPaper automatically locates `libraryfolders.vdf` across standard Steam paths (`~/.steam/...`, `~/.local/share/Steam/...`) and multi-drive libraries.

If Steam lives in a custom path:

```bash
systemctl --user edit app-org.anispaper.ui.service
```

```ini
[Service]
Environment="ANISPAPER_STEAM_VDF=/path/to/steamapps/libraryfolders.vdf"
```

Then run `systemctl --user daemon-reload && systemctl --user restart anispaper.service`.

---

## Roadmap

- **Hyprland / Sway / Niri / Wayfire support:** The daemon, renderers, UI, and `/dev/shm/anispaper-<OUTPUT>` bridge are already compositor-agnostic — adding a lightweight `zwlr_layer_shell_v1` background client + Hyprland IPC occlusion watcher unlocks wlroots compositors with zero `plasmashell` overhead.
- **Zero-copy DMA-BUF presentation** from VA-API / OpenGL straight to the compositor.
- **Per-Activity wallpapers** ([#4](https://github.com/NixaXI/AnisPaper/issues/4)) and packaged **AppImage** releases.

---

## Troubleshooting

| Symptom | Things to try |
| --- | --- |
| `AnisPaper Frame` missing | `ls ~/.local/share/plasma/wallpapers/org.anispaper.frame` — reopen Wallpaper settings |
| Daemon won’t start | `systemctl --user status anispaper.service` + journal; `which anis-paperd` |
| Steam wallpapers missing | Confirm `ANISPAPER_STEAM_VDF` path and that Workshop downloads finished |
| Scene `renderer unavailable` | Check logs; `ls ~/.local/bin/anis-paper-scene-engine`; test another Workshop scene |

When filing an issue, include distro, Plasma version, Wayland/X11, GPU/driver, outputs, wallpaper type/ID, and recent journal lines. Never attach copyrighted Workshop project files.

---

## Uninstall

```bash
systemctl --user disable --now app-org.anispaper.ui.service 2>/dev/null || true
systemctl --user disable --now anispaper.service 2>/dev/null || true

rm -f ~/.local/bin/anis-paperd \
      ~/.local/bin/anis-paper-video-engine \
      ~/.local/bin/anis-paper-web-engine \
      ~/.local/bin/anis-paper-scene-engine \
      ~/.local/bin/anis-paper-ui \
      ~/.local/bin/anispaper-plasma-output-map
rm -rf ~/.local/share/plasma/wallpapers/org.anispaper.frame \
       ~/.local/share/kwin/scripts/anispaper-fullscreen \
       ~/.local/libexec/anispaper \
       ~/.local/share/anispaper
rm -f ~/.local/share/systemd/user/app-org.anispaper.ui.service \
      ~/.local/share/systemd/user/anispaper.service \
      ~/.local/share/applications/org.anispaper.ui.desktop \
      ~/.local/share/icons/hicolor/256x256/apps/anis-star.png

systemctl --user daemon-reload
```

---

## Contributing & License

Pull requests, bug reports, packaging help, and GPU/compositor test reports are welcome — see [CONTRIBUTING.md](CONTRIBUTING.md).

AnisPaper is licensed under the **GNU General Public License v3.0 or later** — see [LICENSE](LICENSE). The Scene engine statically links a customized [Almamu/linux-wallpaperengine](https://github.com/Almamu/linux-wallpaperengine) (GPL-3.0-or-later) into `anis-paper-scene-engine`; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [third_party/ANISPAPER.md](third_party/ANISPAPER.md).
