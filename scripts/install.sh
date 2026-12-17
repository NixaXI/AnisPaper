#!/usr/bin/env bash
# AnisPaper one-click local installer.
#
# Builds from source into $HOME/.local (no sudo for the install itself) and
# enables the user systemd service.  Dependency installation is attempted on
# Arch, Fedora/Nobara, Debian/Ubuntu, and openSUSE, and can be skipped with
# ANISPAPER_SKIP_DEPS=1.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ANISPAPER_BUILD_DIR:-$REPO_ROOT/build}"
PREFIX="${ANISPAPER_PREFIX:-$HOME/.local}"
BUILD_TYPE="${ANISPAPER_BUILD_TYPE:-Release}"

log() { printf '\n\033[1;33m==>\033[0m %s\n' "$*"; }

detect_distro() {
  if [[ -r /etc/os-release ]]; then
    # shellcheck disable=SC1091
    . /etc/os-release
    echo "${ID:-unknown} ${ID_LIKE:-}"
  else
    echo unknown
  fi
}

install_deps_arch() {
  sudo pacman -S --needed --noconfirm \
    base-devel cmake ninja pkgconf \
    qt6-base qt6-declarative qt6-webengine qt6-webchannel \
    kauth \
    wayland wayland-protocols \
    mpv libva libjpeg-turbo glm \
    mesa glew freeglut \
    sdl2 lz4 ffmpeg libpulse freetype2 dbus python \
    libx11 libxrandr libxinerama libxcursor libxi libxxf86vm
}

install_deps_fedora() {
  sudo dnf install -y \
    gcc-c++ cmake ninja-build pkgconf-pkg-config \
    qt6-qtbase-devel qt6-qtdeclarative-devel \
    qt6-qtwebengine-devel qt6-qtwebchannel-devel \
    wayland-devel wayland-protocols-devel \
    mpv-devel libva-devel libjpeg-turbo-devel glm-devel gmp-devel \
    mesa-libGL-devel 'pkgconfig(egl)' glew-devel freeglut-devel \
    'pkgconfig(sdl2)' lz4-devel \
    'pkgconfig(libavformat)' 'pkgconfig(libavcodec)' 'pkgconfig(libavutil)' \
    'pkgconfig(libswscale)' 'pkgconfig(libswresample)' \
    pulseaudio-libs-devel freetype-devel dbus-devel python3 \
    zlib-ng-compat-devel \
    libX11-devel libXrandr-devel libXinerama-devel \
    libXcursor-devel libXi-devel libXxf86vm-devel
}

install_deps_debian() {
  sudo apt-get update
  sudo apt-get install -y \
    build-essential cmake pkg-config ninja-build \
    qt6-base-dev qt6-declarative-dev \
    qt6-webengine-dev qt6-webchannel-dev \
    libkf6auth-dev \
    libwayland-dev wayland-protocols \
    libmpv-dev libva-dev libavformat-dev libavcodec-dev libavutil-dev \
    libswscale-dev libswresample-dev libjpeg-dev libglm-dev \
    libglew-dev freeglut3-dev \
    libsdl2-dev liblz4-dev libpulse-dev libfreetype-dev libdbus-1-dev \
    python3 \
    libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev \
    libxxf86vm-dev
}

install_deps_opensuse() {
  sudo zypper --non-interactive install --no-recommends \
    gcc-c++ cmake ninja pkg-config \
    qt6-base-devel qt6-declarative-devel \
    qt6-webengine-devel qt6-webchannel-devel \
    wayland-devel wayland-protocols-devel \
    mpv-devel libva-devel libjpeg8-devel glm-devel \
    Mesa-libGL-devel Mesa-libEGL-devel glew-devel freeglut-devel \
    'pkgconfig(sdl2)' liblz4-devel \
    'pkgconfig(libavformat)' 'pkgconfig(libavcodec)' 'pkgconfig(libavutil)' \
    'pkgconfig(libswscale)' 'pkgconfig(libswresample)' \
    libpulse-devel freetype2-devel dbus-1-devel python3 zlib-devel \
    libX11-devel libXrandr-devel libXinerama-devel \
    libXcursor-devel libXi-devel libXxf86vm-devel
}

main() {
  log "AnisPaper installer (repo: $REPO_ROOT)"

  if [[ "${ANISPAPER_SKIP_DEPS:-0}" != "1" ]]; then
    local distro_info
    distro_info="$(detect_distro)"
    case " $distro_info " in
      *" arch "*|*" cachyos "*|*" endeavouros "*|*" manjaro "*|*" garuda "*)
        log "Installing build dependencies (pacman)"
        install_deps_arch
        ;;
      *" fedora "*|*" nobara "*|*" ultramarine "*|*" rhel "*|*" rocky "*|*" almalinux "*)
        log "Installing build dependencies (dnf)"
        install_deps_fedora
        ;;
      *" debian "*|*" ubuntu "*|*" kubuntu "*|*" neon "*|*" linuxmint "*|*" pop "*)
        log "Installing build dependencies (apt)"
        install_deps_debian
        ;;
      *" opensuse"*|*" suse "*|*" sles "*)
        log "Installing build dependencies (zypper)"
        install_deps_opensuse
        ;;
      *)
        log "Unknown distro ('$distro_info'): skipping dependency install."
        log "Install the dependencies listed in README.md and re-run."
        ;;
    esac
  else
    log "Skipping dependency installation (ANISPAPER_SKIP_DEPS=1)"
  fi

  if [[ ! -f /usr/include/glm/glm.hpp && -f "$HOME/.local/include/glm/glm.hpp" ]]; then
    export CPATH="$HOME/.local/include${CPATH:+:$CPATH}"
  fi

  log "Configuring ($BUILD_TYPE, prefix: $PREFIX)"
  cmake -S "$REPO_ROOT" -B "$BUILD_DIR" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX"

  log "Building ($(nproc) jobs) — the first Scene build can take a while"
  cmake --build "$BUILD_DIR" -j"$(nproc)"

  log "Installing into $PREFIX"
  cmake --install "$BUILD_DIR"

  log "Enabling the user daemon"
  rm -f "$PREFIX/share/systemd/user/anispaper.service"
  systemctl --user daemon-reload
  systemctl --user disable anispaper.service 2>/dev/null || true
  systemctl --user enable --now app-org.anispaper.ui.service

  cat <<EOF

AnisPaper installed.

  1. Select the "AnisPaper Frame" wallpaper type in Plasma (once).
  2. Optional: enable per-monitor pause when covered:
       System Settings -> Window Management -> KWin Scripts -> anispaper-fullscreen
  3. Launch "AnisPaper" (anis-paper-ui) and apply a wallpaper.
  4. Logs: journalctl --user -u anispaper.service -f

Re-run this script any time to update. Uninstall steps are in README.md.
EOF
}

main "$@"
