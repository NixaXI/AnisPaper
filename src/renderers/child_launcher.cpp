#include "child_launcher.h"
#include "renderer_child.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QStringList>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

namespace {

QString engineBinaryName(const QString &type) {
  if (type == QStringLiteral("video")) {
    return QStringLiteral("anis-paper-video-engine");
  }
  if (type == QStringLiteral("web")) {
    return QStringLiteral("anis-paper-web-engine");
  }
  if (type == QStringLiteral("scene")) {
    return QStringLiteral("anis-paper-scene-engine");
  }
  return {};
}

QString engineEnvOverride(const QString &type) {
  if (type == QStringLiteral("video")) {
    return qEnvironmentVariable("ANISPAPER_VIDEO_ENGINE_BIN");
  }
  if (type == QStringLiteral("web")) {
    return qEnvironmentVariable("ANISPAPER_WEB_ENGINE_BIN");
  }
  if (type == QStringLiteral("scene")) {
    return qEnvironmentVariable("ANISPAPER_SCENE_ENGINE_BIN");
  }
  return {};
}

QString executableDirFromProcSelf() {
  char buf[4096];
  const ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len <= 0) return {};
  buf[len] = '\0';
  return QFileInfo(QString::fromLocal8Bit(buf)).absolutePath();
}

}  // namespace

QString resolveRendererEngineBinary(const QString &type) {
  const QString binName = engineBinaryName(type);
  if (binName.isEmpty()) return {};

  const QString overridePath = engineEnvOverride(type).trimmed();
  if (!overridePath.isEmpty()) {
    return QFileInfo(overridePath).isFile() ? overridePath : QString();
  }

  QStringList searchDirs;
  if (QCoreApplication::instance()) {
    searchDirs << QCoreApplication::applicationDirPath();
  } else {
    const QString selfDir = executableDirFromProcSelf();
    if (!selfDir.isEmpty()) searchDirs << selfDir;
  }
#ifdef ANISPAPER_BUILD_BIN_DIR
  searchDirs << QStringLiteral(ANISPAPER_BUILD_BIN_DIR);
#endif
#ifdef ANISPAPER_INSTALL_BIN_DIR
  searchDirs << QStringLiteral(ANISPAPER_INSTALL_BIN_DIR);
#endif
  searchDirs.removeDuplicates();

  for (const QString &dir : searchDirs) {
    if (dir.isEmpty()) continue;
    const QString candidate = dir + QLatin1Char('/') + binName;
    if (QFileInfo(candidate).isFile()) {
      return candidate;
    }
  }
  return {};
}

bool isRendererChildInvocation(int argc, char **argv) {
  for (int index = 1; index < argc; ++index) {
    if (std::strcmp(argv[index], "--renderer-child") == 0) {
      return true;
    }
  }
  return false;
}

int runRendererChild(int argc, char **argv) {
  QString type;
  for (int index = 1; index + 1 < argc; ++index) {
    if (std::strcmp(argv[index], "--type") == 0) {
      type = QString::fromLocal8Bit(argv[index + 1]).trimmed().toLower();
      break;
    }
  }

  const QString target = resolveRendererEngineBinary(type);
  if (target.isEmpty()) {
    const std::string line =
        "{\"event\":\"fatal\",\"message\":\"renderer engine binary unavailable\"}\n";
    ::fwrite(line.data(), 1, line.size(), stdout);
    ::fflush(stdout);
    return 2;
  }

  const QByteArray nativeTarget = target.toLocal8Bit();
  std::vector<char *> execArgv;
  execArgv.reserve(static_cast<size_t>(argc) + 1);
  execArgv.push_back(const_cast<char *>(nativeTarget.constData()));
  for (int i = 1; i < argc; ++i) {
    execArgv.push_back(argv[i]);
  }
  execArgv.push_back(nullptr);

  ::execv(nativeTarget.constData(), execArgv.data());
  const std::string line =
      "{\"event\":\"fatal\",\"message\":\"failed to exec renderer engine\"}\n";
  ::fwrite(line.data(), 1, line.size(), stdout);
  ::fflush(stdout);
  return 2;
}
