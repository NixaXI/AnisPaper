#include "compositor_backend.h"

#include "../common/wayland_monitor.h"

#include <QStringList>

namespace {

DesktopBackendInfo makeInfo(PresentationBackend presentation,
                            CompositorKind compositor,
                            bool hasHyprlandIpc) {
  DesktopBackendInfo info;
  info.presentation = presentation;
  info.compositor = compositor;
  info.hasHyprlandIpc = hasHyprlandIpc;
  info.presentationName = presentation == PresentationBackend::LayerShell
                              ? QStringLiteral("layer-shell")
                              : QStringLiteral("plasma");
  switch (compositor) {
    case CompositorKind::KWin:
      info.compositorName = QStringLiteral("kwin");
      break;
    case CompositorKind::Hyprland:
      info.compositorName = QStringLiteral("hyprland");
      break;
    case CompositorKind::WlrLayerShell:
      info.compositorName = QStringLiteral("wlr-layer-shell");
      break;
    case CompositorKind::X11:
      info.compositorName = QStringLiteral("x11");
      break;
    case CompositorKind::Unknown:
      info.compositorName = QStringLiteral("unknown");
      break;
  }
  return info;
}

bool desktopTokensContain(const QStringList &tokens, const QStringList &needles) {
  for (const QString &token : tokens) {
    for (const QString &needle : needles) {
      if (token == needle || token.contains(needle)) return true;
    }
  }
  return false;
}

}  // namespace

DesktopBackendInfo detectDesktopBackend(
    const QString &sessionType,
    const QString &xdgCurrentDesktop,
    const QString &hyprlandSignature,
    const QString &swaySock,
    const QString &overrideBackend,
    bool kwinBusRegistered) {
  const QString session = sessionType.trimmed().toLower();
  const QString forced = overrideBackend.trimmed().toLower();
  const bool hasHyprSig = !hyprlandSignature.trimmed().isEmpty();
  const bool hasSway = !swaySock.trimmed().isEmpty();

  QStringList tokens;
  for (const QString &raw :
       xdgCurrentDesktop.toLower().split(QLatin1Char(':'), Qt::SkipEmptyParts)) {
    const QString trimmed = raw.trimmed();
    if (!trimmed.isEmpty()) tokens << trimmed;
  }
  const bool isHyprDesktop =
      hasHyprSig || desktopTokensContain(tokens, {QStringLiteral("hyprland")});

  if (forced == QStringLiteral("layer-shell") ||
      forced == QStringLiteral("layershell") ||
      forced == QStringLiteral("hyprland") ||
      forced == QStringLiteral("wlr")) {
    return makeInfo(PresentationBackend::LayerShell,
                    isHyprDesktop || forced == QStringLiteral("hyprland")
                        ? CompositorKind::Hyprland
                        : CompositorKind::WlrLayerShell,
                    hasHyprSig);
  }
  if (forced == QStringLiteral("plasma") || forced == QStringLiteral("kwin")) {
    return makeInfo(PresentationBackend::Plasma,
                    session == QStringLiteral("x11") ? CompositorKind::X11
                                                     : CompositorKind::KWin,
                    false);
  }

  if (session == QStringLiteral("x11")) {
    return makeInfo(PresentationBackend::Plasma, CompositorKind::X11, false);
  }

  if (isHyprDesktop) {
    return makeInfo(PresentationBackend::LayerShell, CompositorKind::Hyprland,
                    hasHyprSig);
  }

  if (desktopTokensContain(tokens, {QStringLiteral("kde"), QStringLiteral("plasma")})) {
    return makeInfo(PresentationBackend::Plasma, CompositorKind::KWin, false);
  }

  if (hasSway ||
      desktopTokensContain(tokens, {QStringLiteral("sway"), QStringLiteral("niri"),
                                    QStringLiteral("river"), QStringLiteral("labwc"),
                                    QStringLiteral("wayfire"), QStringLiteral("wlroots"),
                                    QStringLiteral("dwl"), QStringLiteral("mangowc")})) {
    return makeInfo(PresentationBackend::LayerShell, CompositorKind::WlrLayerShell,
                    false);
  }

  if (kwinBusRegistered) {
    return makeInfo(PresentationBackend::Plasma, CompositorKind::KWin, false);
  }

  if (session == QStringLiteral("wayland")) {
    return makeInfo(PresentationBackend::LayerShell, CompositorKind::WlrLayerShell,
                    false);
  }

  return makeInfo(PresentationBackend::Plasma, CompositorKind::Unknown, false);
}

DesktopBackendInfo detectCurrentDesktopBackend(bool kwinBusRegistered) {
  return detectDesktopBackend(
      graphicalSessionType(),
      qEnvironmentVariable("XDG_CURRENT_DESKTOP"),
      qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE"),
      qEnvironmentVariable("SWAYSOCK"),
      qEnvironmentVariable("ANISPAPER_BACKEND"),
      kwinBusRegistered);
}
