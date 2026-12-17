%global debug_package %{nil}
%{!?pkg_version:%define pkg_version 0.3.0}

Name:           anispaper
Version:        %{pkg_version}
Release:        1%{?dist}
Summary:        Crash-isolated live wallpaper engine for KDE Plasma 6 / Wayland
License:        GPL-3.0-or-later
URL:            https://github.com/NixaXI/AnisPaper
Source0:        anispaper-%{version}-src.tar.gz

BuildRequires:  cmake >= 3.20
BuildRequires:  gcc-c++
BuildRequires:  ninja-build
BuildRequires:  pkgconfig
BuildRequires:  qt6-qtbase-devel
BuildRequires:  qt6-qtdeclarative-devel
BuildRequires:  qt6-qtwebengine-devel
BuildRequires:  qt6-qtwebchannel-devel
BuildRequires:  wayland-devel
BuildRequires:  wayland-protocols-devel
BuildRequires:  pkgconfig(mpv)
BuildRequires:  pkgconfig(libva)
BuildRequires:  pkgconfig(libva-drm)
BuildRequires:  pkgconfig(libjpeg)
BuildRequires:  glm-devel
BuildRequires:  gmp-devel
BuildRequires:  pkgconfig(gl)
BuildRequires:  pkgconfig(egl)
BuildRequires:  pkgconfig(glew)
BuildRequires:  pkgconfig(glut)
BuildRequires:  pkgconfig(sdl2)
BuildRequires:  pkgconfig(liblz4)
BuildRequires:  pkgconfig(libavformat)
BuildRequires:  pkgconfig(libavcodec)
BuildRequires:  pkgconfig(libavutil)
BuildRequires:  pkgconfig(libswscale)
BuildRequires:  pkgconfig(libswresample)
BuildRequires:  pkgconfig(libpulse)
BuildRequires:  pkgconfig(freetype2)
BuildRequires:  pkgconfig(dbus-1)
BuildRequires:  pkgconfig(zlib)
BuildRequires:  pkgconfig(x11)
BuildRequires:  pkgconfig(xrandr)
BuildRequires:  pkgconfig(xinerama)
BuildRequires:  pkgconfig(xcursor)
BuildRequires:  pkgconfig(xi)
BuildRequires:  pkgconfig(xxf86vm)

Requires:       python3
Requires:       qt6-qtdeclarative
Requires:       qt6-qtwebchannel
Requires:       qt6-qtwebengine

%description
AnisPaper runs Wallpaper Engine Scene and native FFmpeg/VA-API Video wallpapers
in isolated child processes behind a watchdog, streaming frames straight to KDE
Plasma 6 via POSIX shared memory (/dev/shm) with zero SSD writes.

%prep
%autosetup -n AnisPaper-%{version}

%build
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=%{_prefix} \
  -DANISPAPER_SYSTEMD_USER_DIR=lib/systemd/user \
  -DANISPAPER_ENABLE_SCENE_ENGINE=ON \
  -DBUILD_TESTING=OFF
cmake --build build -j"%{_smp_build_ncpus}"

%install
DESTDIR=%{buildroot} cmake --install build

%post
cat <<'EOF'
AnisPaper installed. Enable the user daemon for your session:
  systemctl --user daemon-reload
  systemctl --user enable --now app-org.anispaper.ui.service
Then select "AnisPaper Frame" under Desktop and Wallpaper and run anis-paper-ui.
EOF

%files
%license LICENSE THIRD_PARTY_NOTICES.md
%doc README.md
%{_bindir}/anis-paperd
%{_bindir}/anis-paper-ui
%{_bindir}/anis-paper-video-engine
%{_bindir}/anis-paper-web-engine
%{_bindir}/anis-paper-scene-engine
%{_bindir}/anispaper-plasma-output-map
%{_prefix}/libexec/anispaper/
%{_datadir}/anispaper/
%{_datadir}/applications/org.anispaper.ui.desktop
%{_datadir}/color-schemes/AnisStarlight.colors
%{_datadir}/icons/hicolor/256x256/apps/anis-star.png
%{_datadir}/plasma/wallpapers/org.anispaper.frame/
%{_datadir}/kwin/scripts/anispaper-fullscreen/
%{_prefix}/lib/systemd/user/app-org.anispaper.ui.service

%changelog
* Thu Dec 17 2026 NixaXI <https://github.com/NixaXI/AnisPaper> - 0.3.0-1
- Release 0.3.0 with multi-distro packaging, Starlight UI polish, and direct Steam Workshop download support
