#pragma once

#include <QJsonArray>
#include <QLocalSocket>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

// Pure helper for unit tests and live Hyprland IPC queries.
// Computes the sorted list of monitor names whose wallpaper is occluded by a
// fullscreen/maximized window or by opaque windows covering >= coverageThreshold
// of the monitor's usable work area.
QStringList computeHyprlandCoveredOutputs(const QJsonArray &monitors,
                                          const QJsonArray &clients,
                                          double coverageThreshold = 0.97);

QString resolveHyprlandSocketDir();

class HyprlandOcclusionWatcher : public QObject {
  Q_OBJECT

 public:
  explicit HyprlandOcclusionWatcher(QObject *parent = nullptr);
  ~HyprlandOcclusionWatcher() override;

  void start(const QString &socketDir = {});
  void stop();
  bool isRunning() const { return active_; }
  QString socketDir() const { return socketDir_; }

 signals:
  void coveredOutputsChanged(const QStringList &outputs);

 private:
  void connectEventSocket();
  void onEventReadyRead();
  void scheduleRefresh();
  void refreshNow();
  void finishRefresh(const QJsonArray &monitors, const QJsonArray &clients);
  static bool isRelevantEvent(const QByteArray &line);

  bool active_ = false;
  QString socketDir_;
  QLocalSocket *eventSocket_ = nullptr;
  QByteArray readBuffer_;
  QTimer debounceTimer_;
  QTimer reconnectTimer_;
  bool queryInFlight_ = false;
  bool queryQueued_ = false;
  bool hasReported_ = false;
  QStringList lastReported_;
};
