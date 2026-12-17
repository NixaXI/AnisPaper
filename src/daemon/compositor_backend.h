#pragma once

#include <QString>

enum class PresentationBackend {
  Plasma,
  LayerShell,
};

enum class CompositorKind {
  KWin,
  Hyprland,
  WlrLayerShell,
  X11,
  Unknown,
};

struct DesktopBackendInfo {
  PresentationBackend presentation = PresentationBackend::Plasma;
  CompositorKind compositor = CompositorKind::Unknown;
  QString presentationName;
  QString compositorName;
  bool hasHyprlandIpc = false;
};

DesktopBackendInfo detectDesktopBackend(
    const QString &sessionType,
    const QString &xdgCurrentDesktop,
    const QString &hyprlandSignature,
    const QString &swaySock,
    const QString &overrideBackend,
    bool kwinBusRegistered);

DesktopBackendInfo detectCurrentDesktopBackend(bool kwinBusRegistered);
