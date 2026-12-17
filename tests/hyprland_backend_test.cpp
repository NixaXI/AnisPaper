#include "../src/daemon/compositor_backend.h"
#include "../src/daemon/hyprland_occlusion_watcher.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTemporaryDir>

#include <cstdio>
#include <cstdlib>

namespace {

void check(bool cond, const char *expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    std::exit(1);
  }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

QJsonObject makeMonitor(int id, const QString &name, int activeWs,
                        int x, int y, int w, int h, double scale = 1.0,
                        int transform = 0, int specialWs = 0,
                        QList<int> reserved = {0, 0, 0, 0}) {
  QJsonArray resArr;
  for (int v : reserved) resArr.append(v);
  return QJsonObject{
      {"id", id},
      {"name", name},
      {"x", x},
      {"y", y},
      {"width", w},
      {"height", h},
      {"scale", scale},
      {"transform", transform},
      {"reserved", resArr},
      {"activeWorkspace", QJsonObject{{"id", activeWs}}},
      {"specialWorkspace", QJsonObject{{"id", specialWs}}},
  };
}

QJsonObject makeClient(int monitorId, int wsId, int x, int y, int w, int h,
                       int fullscreen = 0, bool mapped = true,
                       bool hidden = false, bool pinned = false) {
  return QJsonObject{
      {"mapped", mapped},
      {"hidden", hidden},
      {"pinned", pinned},
      {"monitor", monitorId},
      {"workspace", QJsonObject{{"id", wsId}}},
      {"at", QJsonArray{x, y}},
      {"size", QJsonArray{w, h}},
      {"fullscreen", fullscreen},
      {"fullscreenClient", fullscreen},
  };
}

void testBackendDetection() {
  // Live KDE Plasma 6 Wayland must ALWAYS select Plasma/KWin.
  {
    const auto info = detectDesktopBackend("wayland", "KDE", "", "", "", true);
    CHECK(info.presentation == PresentationBackend::Plasma);
    CHECK(info.compositor == CompositorKind::KWin);
    CHECK(info.presentationName == "plasma");
    CHECK(!info.hasHyprlandIpc);
  }
  // KDE X11 stays Plasma/X11.
  {
    const auto info = detectDesktopBackend("x11", "KDE", "", "", "", false);
    CHECK(info.presentation == PresentationBackend::Plasma);
    CHECK(info.compositor == CompositorKind::X11);
  }
  // Hyprland via HYPRLAND_INSTANCE_SIGNATURE.
  {
    const auto info = detectDesktopBackend("wayland", "Hyprland", "abc123_1700000_1", "", "", false);
    CHECK(info.presentation == PresentationBackend::LayerShell);
    CHECK(info.compositor == CompositorKind::Hyprland);
    CHECK(info.presentationName == "layer-shell");
    CHECK(info.compositorName == "hyprland");
    CHECK(info.hasHyprlandIpc);
  }
  // Sway / Niri / Labwc / River select generic wlr-layer-shell.
  {
    const auto info = detectDesktopBackend("wayland", "niri", "", "", "", false);
    CHECK(info.presentation == PresentationBackend::LayerShell);
    CHECK(info.compositor == CompositorKind::WlrLayerShell);
    CHECK(!info.hasHyprlandIpc);
  }
  {
    const auto info = detectDesktopBackend("wayland", "", "", "/run/user/1000/sway-ipc.sock", "", false);
    CHECK(info.presentation == PresentationBackend::LayerShell);
    CHECK(info.compositor == CompositorKind::WlrLayerShell);
  }
  // Explicit override forces layer-shell even on KDE (for nested/testing).
  {
    const auto info = detectDesktopBackend("wayland", "KDE", "", "", "layer-shell", true);
    CHECK(info.presentation == PresentationBackend::LayerShell);
  }
  // Explicit override forces plasma even if Hyprland env is set.
  {
    const auto info = detectDesktopBackend("wayland", "Hyprland", "sig", "", "plasma", false);
    CHECK(info.presentation == PresentationBackend::Plasma);
  }
}

void testOcclusionMath() {
  const QJsonArray monitors{
      makeMonitor(0, "DP-1", 1, 0, 0, 1920, 1080, 1.0, 0, 0, {0, 32, 0, 0}),
      makeMonitor(1, "HDMI-A-1", 2, 1920, 0, 1920, 1080, 1.5, 0, 0, {0, 0, 0, 0}),
  };

  // 1. Fullscreen (mode 2) on DP-1 pauses ONLY DP-1.
  {
    const QJsonArray clients{
        makeClient(0, 1, 0, 0, 1920, 1080, 2),
        makeClient(1, 2, 1940, 20, 600, 400, 0),
    };
    const QStringList covered = computeHyprlandCoveredOutputs(monitors, clients);
    CHECK(covered == QStringList{"DP-1"});
  }

  // 2. Maximized (mode 1) on HDMI-A-1 pauses HDMI-A-1.
  {
    const QJsonArray clients{
        makeClient(1, 2, 1920, 0, 1280, 720, 1),
    };
    const QStringList covered = computeHyprlandCoveredOutputs(monitors, clients);
    CHECK(covered == QStringList{"HDMI-A-1"});
  }

  // 3. Default Hyprland gaps_out=20 on 1080p (~94.3% area) must NOT falsely pause.
  {
    const QJsonArray clients{
        makeClient(0, 1, 20, 52, 1880, 1008, 0),
    };
    const QStringList covered = computeHyprlandCoveredOutputs(monitors, clients);
    CHECK(covered.isEmpty());
  }

  // 4. Zero-gap opaque tiled window filling logical work area at 1.5x scale (1280x720).
  {
    const QJsonArray clients{
        makeClient(1, 2, 1920, 0, 1280, 720, 0),
    };
    const QStringList covered = computeHyprlandCoveredOutputs(monitors, clients);
    CHECK(covered == QStringList{"HDMI-A-1"});
  }

  // 5. Hidden / unmapped / other-workspace clients are ignored.
  {
    const QJsonArray clients{
        makeClient(0, 1, 0, 0, 1920, 1080, 2, false, false),
        makeClient(0, 1, 0, 0, 1920, 1080, 2, true, true),
        makeClient(0, 9, 0, 0, 1920, 1080, 2, true, false),
    };
    const QStringList covered = computeHyprlandCoveredOutputs(monitors, clients);
    CHECK(covered.isEmpty());
  }

  // 6. Special workspace overlay covering DP-1 pauses DP-1.
  {
    const QJsonArray specialMons{
        makeMonitor(0, "DP-1", 1, 0, 0, 1920, 1080, 1.0, 0, -98),
    };
    const QJsonArray clients{
        makeClient(0, -98, 0, 0, 1920, 1080, 2),
    };
    const QStringList covered = computeHyprlandCoveredOutputs(specialMons, clients);
    CHECK(covered == QStringList{"DP-1"});
  }
}

void testLiveHyprlandSockets(QCoreApplication &app) {
  QTemporaryDir dir;
  CHECK(dir.isValid());

  QJsonArray currentMonitors{
      makeMonitor(0, "DP-1", 1, 0, 0, 1920, 1080),
      makeMonitor(1, "HDMI-A-1", 2, 1920, 0, 1920, 1080),
  };
  QJsonArray currentClients{
      makeClient(0, 1, 0, 0, 1920, 1080, 2),
  };

  QLocalServer cmdServer;
  CHECK(cmdServer.listen(dir.path() + "/.socket.sock"));
  QObject::connect(&cmdServer, &QLocalServer::newConnection, &app, [&] {
    while (QLocalSocket *sock = cmdServer.nextPendingConnection()) {
      QObject::connect(sock, &QLocalSocket::readyRead, sock, [&, sock] {
        const QByteArray req = sock->readAll();
        QByteArray payload = "[]";
        if (req.contains("j/monitors")) {
          payload = QJsonDocument(currentMonitors).toJson(QJsonDocument::Compact);
        } else if (req.contains("j/clients")) {
          payload = QJsonDocument(currentClients).toJson(QJsonDocument::Compact);
        }
        sock->write(payload);
        sock->flush();
        sock->disconnectFromServer();
      });
      QObject::connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
    }
  });

  QLocalServer eventServer;
  CHECK(eventServer.listen(dir.path() + "/.socket2.sock"));
  QLocalSocket *eventClient = nullptr;
  QObject::connect(&eventServer, &QLocalServer::newConnection, &app, [&] {
    eventClient = eventServer.nextPendingConnection();
  });

  QList<QStringList> reports;
  HyprlandOcclusionWatcher watcher;
  QObject::connect(&watcher, &HyprlandOcclusionWatcher::coveredOutputsChanged,
                   &app, [&](const QStringList &outputs) { reports.append(outputs); });
  watcher.start(dir.path());

  auto waitUntil = [&](auto pred, int timeoutMs = 2000) -> bool {
    QElapsedTimer timer;
    timer.start();
    while (!pred() && timer.elapsed() < timeoutMs) {
      app.processEvents(QEventLoop::AllEvents, 20);
    }
    return pred();
  };

  CHECK(waitUntil([&] { return reports.size() >= 1 && eventClient != nullptr; }));
  CHECK(reports.last() == QStringList{"DP-1"});

  // Switch DP-1 to empty workspace 3 -> should unpause.
  currentMonitors = QJsonArray{
      makeMonitor(0, "DP-1", 3, 0, 0, 1920, 1080),
      makeMonitor(1, "HDMI-A-1", 2, 1920, 0, 1920, 1080),
  };
  eventClient->write("workspace>>3\n");
  eventClient->flush();
  CHECK(waitUntil([&] { return reports.size() >= 2; }));
  CHECK(reports.last().isEmpty());

  // Fullscreen window appears on HDMI-A-1 -> should pause HDMI-A-1 only.
  currentClients = QJsonArray{
      makeClient(1, 2, 1920, 0, 1920, 1080, 2),
  };
  eventClient->write("fullscreen>>1\n");
  eventClient->flush();
  CHECK(waitUntil([&] { return reports.size() >= 3; }));
  CHECK(reports.last() == QStringList{"HDMI-A-1"});

  watcher.stop();
}

}  // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  testBackendDetection();
  testOcclusionMath();
  testLiveHyprlandSockets(app);
  std::printf("hyprland_backend_test: PASS\n");
  return 0;
}
