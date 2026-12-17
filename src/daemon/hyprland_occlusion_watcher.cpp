#include "hyprland_occlusion_watcher.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <vector>

namespace {

struct Rect {
  double x1{};
  double y1{};
  double x2{};
  double y2{};
};

struct Area {
  double x{};
  double y{};
  double w{};
  double h{};
};

double unionCoverage(const Area &area, const std::vector<Rect> &rects) {
  if (area.w <= 0.0 || area.h <= 0.0 || rects.empty()) return 0.0;
  std::vector<double> xs;
  std::vector<double> ys;
  xs.reserve(rects.size() * 2);
  ys.reserve(rects.size() * 2);
  for (const Rect &r : rects) {
    xs.push_back(r.x1);
    xs.push_back(r.x2);
    ys.push_back(r.y1);
    ys.push_back(r.y2);
  }
  std::sort(xs.begin(), xs.end());
  std::sort(ys.begin(), ys.end());

  std::vector<double> ux;
  ux.push_back(xs.front());
  for (size_t i = 1; i < xs.size(); ++i) {
    if (xs[i] - ux.back() > 0.5) ux.push_back(xs[i]);
  }
  std::vector<double> uy;
  uy.push_back(ys.front());
  for (size_t i = 1; i < ys.size(); ++i) {
    if (ys[i] - uy.back() > 0.5) uy.push_back(ys[i]);
  }

  double covered = 0.0;
  for (size_t ix = 0; ix + 1 < ux.size(); ++ix) {
    const double dx = ux[ix + 1] - ux[ix];
    const double mx = ux[ix] + dx * 0.5;
    for (size_t iy = 0; iy + 1 < uy.size(); ++iy) {
      const double dy = uy[iy + 1] - uy[iy];
      const double my = uy[iy] + dy * 0.5;
      for (const Rect &r : rects) {
        if (mx >= r.x1 && mx <= r.x2 && my >= r.y1 && my <= r.y2) {
          covered += dx * dy;
          break;
        }
      }
    }
  }
  return covered / (area.w * area.h);
}

bool isClientFullscreenOrMaximized(const QJsonObject &client) {
  const QJsonValue fs = client.value(QStringLiteral("fullscreen"));
  if (fs.isBool() && fs.toBool()) return true;
  if (fs.isDouble() && fs.toInt(0) > 0) return true;
  const QJsonValue fsClient = client.value(QStringLiteral("fullscreenClient"));
  if (fsClient.isBool() && fsClient.toBool()) return true;
  if (fsClient.isDouble() && fsClient.toInt(0) > 0) return true;
  return false;
}

}  // namespace

QStringList computeHyprlandCoveredOutputs(const QJsonArray &monitors,
                                          const QJsonArray &clients,
                                          double coverageThreshold) {
  QStringList coveredNames;
  for (const QJsonValue &monVal : monitors) {
    const QJsonObject mon = monVal.toObject();
    const QString monName = mon.value(QStringLiteral("name")).toString().trimmed();
    if (monName.isEmpty()) continue;

    const int monId = mon.value(QStringLiteral("id")).toInt(-1);
    const int activeWs =
        mon.value(QStringLiteral("activeWorkspace")).toObject().value(QStringLiteral("id")).toInt(0);
    const int specialWs =
        mon.value(QStringLiteral("specialWorkspace")).toObject().value(QStringLiteral("id")).toInt(0);

    double scale = mon.value(QStringLiteral("scale")).toDouble(1.0);
    if (scale <= 0.0 || !std::isfinite(scale)) scale = 1.0;

    double rawW = mon.value(QStringLiteral("width")).toDouble(0.0);
    double rawH = mon.value(QStringLiteral("height")).toDouble(0.0);
    const int transform = mon.value(QStringLiteral("transform")).toInt(0);
    if ((transform % 2) != 0) std::swap(rawW, rawH);

    const double logicalW = rawW / scale;
    const double logicalH = rawH / scale;
    const double monX = mon.value(QStringLiteral("x")).toDouble(0.0);
    const double monY = mon.value(QStringLiteral("y")).toDouble(0.0);

    double resLeft = 0.0, resTop = 0.0, resRight = 0.0, resBottom = 0.0;
    const QJsonArray reserved = mon.value(QStringLiteral("reserved")).toArray();
    if (reserved.size() >= 4) {
      resLeft = reserved.at(0).toDouble(0.0);
      resTop = reserved.at(1).toDouble(0.0);
      resRight = reserved.at(2).toDouble(0.0);
      resBottom = reserved.at(3).toDouble(0.0);
    }

    const Area workArea{
        monX + resLeft,
        monY + resTop,
        std::max(0.0, logicalW - resLeft - resRight),
        std::max(0.0, logicalH - resTop - resBottom),
    };

    bool covered = false;
    std::vector<Rect> rects;

    for (const QJsonValue &clientVal : clients) {
      const QJsonObject client = clientVal.toObject();
      if (!client.value(QStringLiteral("mapped")).toBool(false)) continue;
      if (client.value(QStringLiteral("hidden")).toBool(false)) continue;

      const int clientWs =
          client.value(QStringLiteral("workspace")).toObject().value(QStringLiteral("id")).toInt(0);
      const int clientMon = client.value(QStringLiteral("monitor")).toInt(-2);
      const bool pinned = client.value(QStringLiteral("pinned")).toBool(false);

      const bool onActiveWs = (activeWs != 0 && clientWs == activeWs);
      const bool onSpecialWs = (specialWs != 0 && clientWs == specialWs);
      const bool pinnedHere = (pinned && monId >= 0 && clientMon == monId);
      if (!onActiveWs && !onSpecialWs && !pinnedHere) continue;

      // Hyprland tracks fullscreen/maximized per client on its monitor.
      if ((monId < 0 || clientMon == monId) && isClientFullscreenOrMaximized(client)) {
        covered = true;
        break;
      }

      if (workArea.w > 0.0 && workArea.h > 0.0) {
        const QJsonArray at = client.value(QStringLiteral("at")).toArray();
        const QJsonArray sz = client.value(QStringLiteral("size")).toArray();
        if (at.size() >= 2 && sz.size() >= 2) {
          const double cx = at.at(0).toDouble(0.0);
          const double cy = at.at(1).toDouble(0.0);
          const double cw = sz.at(0).toDouble(0.0);
          const double ch = sz.at(1).toDouble(0.0);
          const double x1 = std::max(workArea.x, cx);
          const double y1 = std::max(workArea.y, cy);
          const double x2 = std::min(workArea.x + workArea.w, cx + cw);
          const double y2 = std::min(workArea.y + workArea.h, cy + ch);
          if (x2 - x1 > 1.0 && y2 - y1 > 1.0) {
            rects.push_back(Rect{x1, y1, x2, y2});
          }
        }
      }
    }

    if (!covered && !rects.empty() && unionCoverage(workArea, rects) >= coverageThreshold) {
      covered = true;
    }

    if (covered && !coveredNames.contains(monName)) {
      coveredNames.append(monName);
    }
  }

  coveredNames.sort();
  return coveredNames;
}

QString resolveHyprlandSocketDir() {
  const QString overrideDir = qEnvironmentVariable("ANISPAPER_HYPRLAND_SOCKET_DIR").trimmed();
  if (!overrideDir.isEmpty()) return overrideDir;

  const QString sig = qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE").trimmed();
  if (sig.isEmpty()) return {};

  const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
  if (!runtime.isEmpty()) {
    const QString modern = runtime + QStringLiteral("/hypr/") + sig;
    if (QFileInfo::exists(modern + QStringLiteral("/.socket.sock"))) {
      return modern;
    }
  }
  const QString legacy = QStringLiteral("/tmp/hypr/") + sig;
  if (QFileInfo::exists(legacy + QStringLiteral("/.socket.sock"))) {
    return legacy;
  }
  return runtime.isEmpty() ? legacy : (runtime + QStringLiteral("/hypr/") + sig);
}

HyprlandOcclusionWatcher::HyprlandOcclusionWatcher(QObject *parent)
    : QObject(parent) {
  debounceTimer_.setSingleShot(true);
  debounceTimer_.setInterval(80);
  connect(&debounceTimer_, &QTimer::timeout, this, &HyprlandOcclusionWatcher::refreshNow);

  reconnectTimer_.setSingleShot(true);
  reconnectTimer_.setInterval(3000);
  connect(&reconnectTimer_, &QTimer::timeout, this,
          &HyprlandOcclusionWatcher::connectEventSocket);
}

HyprlandOcclusionWatcher::~HyprlandOcclusionWatcher() { stop(); }

void HyprlandOcclusionWatcher::start(const QString &socketDir) {
  const QString dir = socketDir.isEmpty() ? resolveHyprlandSocketDir() : socketDir;
  if (dir.isEmpty()) return;
  if (active_ && socketDir_ == dir) {
    refreshNow();
    return;
  }
  stop();
  socketDir_ = dir;
  active_ = true;
  hasReported_ = false;
  lastReported_.clear();
  connectEventSocket();
  refreshNow();
}

void HyprlandOcclusionWatcher::stop() {
  active_ = false;
  queryInFlight_ = false;
  queryQueued_ = false;
  debounceTimer_.stop();
  reconnectTimer_.stop();
  readBuffer_.clear();
  if (eventSocket_) {
    QObject::disconnect(eventSocket_, nullptr, this, nullptr);
    eventSocket_->abort();
    eventSocket_->deleteLater();
    eventSocket_ = nullptr;
  }
  hasReported_ = false;
  lastReported_.clear();
}

void HyprlandOcclusionWatcher::connectEventSocket() {
  if (!active_ || socketDir_.isEmpty()) return;
  if (eventSocket_) {
    QObject::disconnect(eventSocket_, nullptr, this, nullptr);
    eventSocket_->abort();
    eventSocket_->deleteLater();
    eventSocket_ = nullptr;
  }
  readBuffer_.clear();
  eventSocket_ = new QLocalSocket(this);
  connect(eventSocket_, &QLocalSocket::readyRead, this,
          &HyprlandOcclusionWatcher::onEventReadyRead);
  connect(eventSocket_, &QLocalSocket::disconnected, this, [this] {
    if (active_) reconnectTimer_.start();
  });
  connect(eventSocket_, &QLocalSocket::errorOccurred, this,
          [this](QLocalSocket::LocalSocketError) {
            if (active_) reconnectTimer_.start();
          });
  connect(eventSocket_, &QLocalSocket::connected, this,
          [this] { scheduleRefresh(); });
  eventSocket_->connectToServer(socketDir_ + QStringLiteral("/.socket2.sock"));
}

bool HyprlandOcclusionWatcher::isRelevantEvent(const QByteArray &line) {
  static constexpr const char *kPrefixes[] = {
      "workspace>>",
      "workspacev2>>",
      "focusedmon>>",
      "focusedmonv2>>",
      "activewindow>>",
      "activewindowv2>>",
      "fullscreen>>",
      "openwindow>>",
      "closewindow>>",
      "movewindow>>",
      "movewindowv2>>",
      "changefloatingmode>>",
      "monitoradded>>",
      "monitoraddedv2>>",
      "monitorremoved>>",
      "monitorremovedv2>>",
      "activespecial>>",
      "activespecialv2>>",
      "pin>>",
  };
  for (const char *prefix : kPrefixes) {
    if (line.startsWith(prefix)) return true;
  }
  return false;
}

void HyprlandOcclusionWatcher::onEventReadyRead() {
  if (!eventSocket_) return;
  readBuffer_.append(eventSocket_->readAll());
  if (readBuffer_.size() > 65536) {
    readBuffer_.clear();
    scheduleRefresh();
    return;
  }
  bool relevant = false;
  while (true) {
    const qsizetype nl = readBuffer_.indexOf('\n');
    if (nl < 0) break;
    const QByteArray line = readBuffer_.left(nl).trimmed();
    readBuffer_.remove(0, nl + 1);
    if (isRelevantEvent(line)) relevant = true;
  }
  if (relevant) scheduleRefresh();
}

void HyprlandOcclusionWatcher::scheduleRefresh() {
  if (!active_) return;
  debounceTimer_.start();
}

namespace {

void asyncQueryJsonArray(QObject *owner, const QString &cmdSocketPath,
                         const QByteArray &command,
                         std::function<void(QJsonArray)> callback) {
  auto *sock = new QLocalSocket(owner);
  auto *timer = new QTimer(sock);
  auto buf = std::make_shared<QByteArray>();
  auto done = std::make_shared<bool>(false);

  auto finish = [sock, timer, buf, done, cb = std::move(callback)](bool parse) {
    if (*done) return;
    *done = true;
    timer->stop();
    QJsonArray out;
    if (parse) {
      QJsonParseError err{};
      const QJsonDocument doc = QJsonDocument::fromJson(*buf, &err);
      if (err.error == QJsonParseError::NoError && doc.isArray()) {
        out = doc.array();
      }
    }
    sock->abort();
    sock->deleteLater();
    cb(out);
  };

  timer->setSingleShot(true);
  timer->setInterval(500);
  QObject::connect(timer, &QTimer::timeout, sock, [finish] { finish(false); });
  QObject::connect(sock, &QLocalSocket::connected, sock, [sock, command] {
    sock->write(command);
    sock->flush();
  });
  QObject::connect(sock, &QLocalSocket::readyRead, sock, [sock, buf] {
    if (buf->size() < 4 * 1024 * 1024) {
      buf->append(sock->readAll());
    }
  });
  QObject::connect(sock, &QLocalSocket::disconnected, sock, [sock, buf, finish] {
    if (sock->isOpen() && buf->size() < 4 * 1024 * 1024) {
      buf->append(sock->readAll());
    }
    finish(true);
  });
  QObject::connect(sock, &QLocalSocket::errorOccurred, sock,
                   [sock, buf, finish](QLocalSocket::LocalSocketError err) {
                     if (err == QLocalSocket::PeerClosedError) {
                       if (sock->isOpen() && buf->size() < 4 * 1024 * 1024) {
                         buf->append(sock->readAll());
                       }
                       finish(true);
                       return;
                     }
                     finish(false);
                   });

  timer->start();
  sock->connectToServer(cmdSocketPath);
}

}  // namespace

void HyprlandOcclusionWatcher::refreshNow() {
  if (!active_ || socketDir_.isEmpty()) return;
  if (queryInFlight_) {
    queryQueued_ = true;
    return;
  }
  queryInFlight_ = true;
  queryQueued_ = false;
  const QString cmdSock = socketDir_ + QStringLiteral("/.socket.sock");
  QPointer<HyprlandOcclusionWatcher> self(this);
  asyncQueryJsonArray(this, cmdSock, QByteArrayLiteral("j/monitors"),
                      [self, cmdSock](QJsonArray monitors) {
                        if (!self || !self->active_) return;
                        if (monitors.isEmpty()) {
                          self->finishRefresh({}, {});
                          return;
                        }
                        asyncQueryJsonArray(
                            self, cmdSock, QByteArrayLiteral("j/clients"),
                            [self, monitors = std::move(monitors)](QJsonArray clients) {
                              if (!self || !self->active_) return;
                              self->finishRefresh(monitors, clients);
                            });
                      });
}

void HyprlandOcclusionWatcher::finishRefresh(const QJsonArray &monitors,
                                             const QJsonArray &clients) {
  queryInFlight_ = false;
  if (!active_) return;
  if (!monitors.isEmpty()) {
    const QStringList covered = computeHyprlandCoveredOutputs(monitors, clients);
    if (!hasReported_ || covered != lastReported_) {
      hasReported_ = true;
      lastReported_ = covered;
      emit coveredOutputsChanged(covered);
    }
  }
  if (queryQueued_) {
    queryQueued_ = false;
    scheduleRefresh();
  }
}
