#include "../common/wayland_monitor.h"
#include "compositor_backend.h"
#include "hyprland_occlusion_watcher.h"
#include "plasma_wallpaper_activator.h"
#include "plasma_login_manager.h"
#include "plasma_login_wallpaper.h"
#include "../renderers/renderer_child.h"
#include "../renderers/renderer_manager.h"
#include "../renderers/static_image_renderer.h"
#include "../renderers/wallpaper_properties.h"

#include <QCoreApplication>
#include <QBuffer>
#include <QCryptographicHash>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDBusServiceWatcher>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QSaveFile>
#include <QSocketNotifier>
#include <QThreadPool>
#include <QTimer>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThread>
#include <QSet>
#include <QHash>

#include <fcntl.h>
#include <malloc.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <optional>
#include <cmath>

namespace {
int g_shutdownPipeWrite = -1;

void appendSignalText(char *buffer, size_t *length, size_t capacity,
                      const char *text) {
  while (*text != '\0' && *length < capacity) {
    buffer[(*length)++] = *text++;
  }
}

void appendSignalUnsigned(char *buffer, size_t *length, size_t capacity,
                          unsigned long long value) {
  char digits[32];
  size_t count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10));
    value /= 10;
  } while (value != 0 && count < sizeof(digits));
  while (count > 0 && *length < capacity) {
    buffer[(*length)++] = digits[--count];
  }
}

void daemonSignalHandler(int signalNumber, siginfo_t *signalInfo, void *) {
  // This handler deliberately uses only async-signal-safe operations.  The
  // pipe still wakes Qt for the normal, orderly shutdown path; stderr keeps
  // the sender evidence even if shutdown races with teardown.
  char buffer[256];
  size_t length = 0;
  appendSignalText(buffer, &length, sizeof(buffer),
                   "ANISPAPER_DAEMON_SIGNAL signal=");
  appendSignalUnsigned(buffer, &length, sizeof(buffer),
                       static_cast<unsigned long long>(signalNumber));
  struct timespec timestamp {};
  if (::clock_gettime(CLOCK_REALTIME, &timestamp) == 0) {
    appendSignalText(buffer, &length, sizeof(buffer), " timestamp=");
    appendSignalUnsigned(buffer, &length, sizeof(buffer),
                         static_cast<unsigned long long>(timestamp.tv_sec));
    appendSignalText(buffer, &length, sizeof(buffer), ".");
    appendSignalUnsigned(buffer, &length, sizeof(buffer),
                         static_cast<unsigned long long>(timestamp.tv_nsec));
  }
  appendSignalText(buffer, &length, sizeof(buffer), " pid=");
  appendSignalUnsigned(buffer, &length, sizeof(buffer),
                       static_cast<unsigned long long>(::getpid()));
  appendSignalText(buffer, &length, sizeof(buffer), " sender_pid=");
  appendSignalUnsigned(
      buffer, &length, sizeof(buffer),
      static_cast<unsigned long long>(signalInfo ? signalInfo->si_pid : 0));
  appendSignalText(buffer, &length, sizeof(buffer), " sender_uid=");
  appendSignalUnsigned(
      buffer, &length, sizeof(buffer),
      static_cast<unsigned long long>(signalInfo ? signalInfo->si_uid : 0));
  appendSignalText(buffer, &length, sizeof(buffer), "\n");
  (void)::write(STDERR_FILENO, buffer, length);
  if (g_shutdownPipeWrite >= 0) {
    const char byte = 1;
    (void)::write(g_shutdownPipeWrite, &byte, sizeof(byte));
  }
}

void removeStaleSceneTransports() {
  const QDir shmDir(QStringLiteral("/dev/shm"));
  const QStringList names = shmDir.entryList(
      {QStringLiteral("anispaper-scene-*")}, QDir::System | QDir::Files);
  static const QRegularExpression namePattern(
      QStringLiteral("^anispaper-scene-([0-9]+)$"));
  for (const QString &name : names) {
    const auto match = namePattern.match(name);
    if (!match.hasMatch()) continue;
    const QString pid = match.captured(1);
    const QString cmdlinePath = QStringLiteral("/proc/") + pid + QStringLiteral("/cmdline");
    QFile cmdline(cmdlinePath);
    const QByteArray command = cmdline.open(QIODevice::ReadOnly)
                                   ? cmdline.read(4096)
                                   : QByteArray();
    if (command.contains("anis-paper-scene-engine") ||
        command.contains("anis-paper-video-engine") ||
        command.contains("anis-paper-web-engine")) {
      continue;
    }
    const QByteArray nativeName = (QStringLiteral("/") + name).toLocal8Bit();
    if (::shm_unlink(nativeName.constData()) == 0) {
      qInfo().noquote() << "removed stale scene transport" << nativeName
                        << "owner pid" << pid;
    }
  }
}

constexpr qsizetype kMaxRequestInput = 1024 * 1024;
constexpr qsizetype kMaxResponse = 4 * 1024 * 1024;
constexpr qint64 kMaxPending = 4LL * 1024 * 1024;
constexpr int kMaxConnections = 32;

QString configHome() { auto v=qEnvironmentVariable("XDG_CONFIG_HOME"); return v.isEmpty()?QDir::homePath()+"/.config":v; }
QString settingsPath() { return configHome()+"/anispaper/settings.json"; }
QString wallpaperStatePath() { return configHome()+"/anispaper/wallpapers.json"; }
QString wallpaperPropertiesPath() { return configHome()+"/anispaper/wallpaper-properties.json"; }
QString runtimeDir() { return qEnvironmentVariable("XDG_RUNTIME_DIR"); }
QString socketPath() { return runtimeDir()+"/anispaper.sock"; }
bool isWithin(const QString &root, const QString &path) { return path==root || path.startsWith(root+QDir::separator()); }
bool integerJson(const QJsonValue &v, int low, int high) { if(!v.isDouble()) return false; const double n=v.toDouble(); return std::isfinite(n) && std::floor(n)==n && n>=low && n<=high; }
bool validScaleMode(const QString &value) {
  return value == QStringLiteral("cover") || value == QStringLiteral("fit") ||
         value == QStringLiteral("stretch");
}
QString canonicalDir(const QString &p) { QFileInfo i(p); return i.isDir() ? i.canonicalFilePath() : QString(); }
QString filesystemIdentity(const QString &path) { struct stat st{}; const auto bytes=path.toUtf8(); return stat(bytes.constData(),&st)==0 ? QString::number(static_cast<qulonglong>(st.st_dev))+":"+QString::number(static_cast<qulonglong>(st.st_ino)) : QString(); }
QString hashId(const QString &prefix, const QString &s) { return prefix+QString::fromLatin1(QCryptographicHash::hash(s.toUtf8(),QCryptographicHash::Sha256).toHex()); }

struct Settings {
  QStringList customFolders;
  QStringList favorites;
  int fpsCap=60;
  double defaultVolume=1.;
  int retryQuota=3;
  QString wallpaperScaleMode=QStringLiteral("cover");
  QString gamingMode=QStringLiteral("auto");
  // User-configured Gaming Mode blacklist: case-insensitive substrings
  // matched against /proc cmdline + exe target (e.g. "sober" for the
  // Sober Android emulator, whose Wine processes carry no Steam evidence).
  // Capped at 64 entries of 128 chars; patterns shorter than 2 chars are
  // dropped because they would match nearly every process.
  QStringList gamingBlacklist;
  bool pauseOnCover=true;
  bool corrupt=false;
};
bool validGamingMode(const QString &value) {
  return value == QStringLiteral("auto") || value == QStringLiteral("on") ||
         value == QStringLiteral("off");
}
bool parseGamingBlacklist(const QJsonValue &value, QStringList *out) {
  if (!value.isArray()) return false;
  QStringList patterns;
  for (const auto &entry : value.toArray()) {
    if (!entry.isString()) return false;
    const QString pattern = entry.toString().trimmed().toLower();
    if (pattern.isEmpty()) continue;
    if (pattern.size() < 2 || pattern.size() > 128) return false;
    if (!patterns.contains(pattern)) patterns << pattern;
    if (patterns.size() > 64) return false;
  }
  if (out) *out = patterns;
  return true;
}
QJsonObject asJson(const Settings&s) {
  QJsonArray roots;
  for(const auto&x:s.customFolders) roots.append(x);
  QJsonArray favorites;
  for(const auto&x:s.favorites) favorites.append(x);
  QJsonArray blacklist;
  for(const auto&x:s.gamingBlacklist) blacklist.append(x);
  return {{"customFolders",roots},
          {"favorites",favorites},
          {"fpsCap",s.fpsCap},
          {"defaultVolume",s.defaultVolume},
          {"retryQuota",s.retryQuota},
          {"gamingMode",s.gamingMode},
          {"gamingBlacklist",blacklist},
          {"pauseOnCover",s.pauseOnCover},
          {"wallpaper", QJsonObject{{"scaleMode", s.wallpaperScaleMode}}}};
}

class SettingsStore {
 public:
  Settings load() {
    Settings s; QFile f(settingsPath()); if(!f.exists()) return s;
    if(!f.open(QIODevice::ReadOnly) || f.size()>5*1024*1024) return bad("settings unreadable or oversized");
    QJsonParseError e; auto d=QJsonDocument::fromJson(f.readAll(),&e); if(e.error!=QJsonParseError::NoError || !d.isObject()) return bad("settings corrupt: "+e.errorString());
    auto o=d.object(); const QSet<QString> known{"customFolders","favorites","fpsCap","defaultVolume","retryQuota","gamingMode","gamingBlacklist","pauseOnCover","wallpaper"}; for(auto it=o.begin();it!=o.end();++it) if(!known.contains(it.key())) return bad("settings has unknown fields");
    if(!o.value("customFolders").isArray() || !integerJson(o.value("fpsCap"),1,240) || !o.value("defaultVolume").isDouble() || o.value("defaultVolume").toDouble()<0 || o.value("defaultVolume").toDouble()>1 || !integerJson(o.value("retryQuota"),0,10)) return bad("settings values invalid");
    if (o.contains("favorites") && !o.value("favorites").isArray()) return bad("settings favorites invalid");
    if (o.contains("gamingMode") &&
        (!o.value("gamingMode").isString() ||
         !validGamingMode(o.value("gamingMode").toString()))) return bad("settings gamingMode invalid");
    if (o.contains("gamingBlacklist")) {
      QStringList patterns;
      if (!parseGamingBlacklist(o.value("gamingBlacklist"), &patterns))
        return bad("settings gamingBlacklist invalid");
      s.gamingBlacklist = patterns;
    }
    if (o.contains("pauseOnCover")) {
      if (!o.value("pauseOnCover").isBool()) return bad("settings pauseOnCover invalid");
      s.pauseOnCover = o.value("pauseOnCover").toBool();
    }
    if (o.contains("wallpaper")) {
      const auto wallpaper=o.value("wallpaper");
      if(!wallpaper.isObject()) return bad("settings wallpaper invalid");
      const auto object=wallpaper.toObject();
      const auto mode=object.value("scaleMode");
      if(object.size()!=1 || !mode.isString() || !validScaleMode(mode.toString())) return bad("settings wallpaper scaleMode invalid");
      s.wallpaperScaleMode=mode.toString();
    }
    for(auto v:o.value("customFolders").toArray()) { if(!v.isString()) return bad("settings customFolders invalid"); auto c=canonicalDir(v.toString()); if(!c.isEmpty() && !s.customFolders.contains(c)) s.customFolders<<c; }
    for(auto v:o.value("favorites").toArray()) {
      if(!v.isString()) return bad("settings favorites invalid");
      const auto id=v.toString().trimmed();
      if(id.isEmpty() || id.size()>512) return bad("settings favorites invalid");
      if(!s.favorites.contains(id)) s.favorites<<id;
      if(s.favorites.size()>10000) return bad("settings favorites invalid");
    }
    s.fpsCap=o.value("fpsCap").toInt(); s.defaultVolume=o.value("defaultVolume").toDouble(); s.retryQuota=o.value("retryQuota").toInt();
    if (o.contains("gamingMode")) s.gamingMode=o.value("gamingMode").toString();
    return s;
  }
  bool save(const Settings&s, QString *error) {
    static bool testFailureConsumed=false;
    if(qEnvironmentVariable("ANISPAPER_TEST_FAIL_SAVE_ONCE")=="1"&&!testFailureConsumed) { testFailureConsumed=true; *error="test forced save failure"; return false; }
    QDir().mkpath(QFileInfo(settingsPath()).absolutePath()); QSaveFile f(settingsPath());
    if(!f.open(QIODevice::WriteOnly)) { *error=f.errorString(); return false; }
    if(f.write(QJsonDocument(asJson(s)).toJson(QJsonDocument::Compact))<0 || !f.commit()) { *error=f.errorString(); return false; } return true;
  }
 private: Settings bad(const QString&m) { qWarning().noquote()<<m<<"; using defaults without overwriting file"; Settings s; s.corrupt=true; return s; }
};


QHash<QString, QString> loadWallpaperState(QHash<QString, QString> *identities) {
  QHash<QString, QString> state;
  QFile file(wallpaperStatePath());
  if (!file.exists()) return state;

  if (!file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024) {
    qWarning().noquote() << "wallpaper restore state unreadable; ignoring it";
    return {};
  }

  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
    qWarning().noquote() << "wallpaper restore state corrupt; ignoring it";
    return {};
  }

  const QJsonObject root = document.object();
  const int version = root.value("version").toInt(-1);
  if ((version != 1 && version != 2) || !root.value("outputs").isObject()) {
    qWarning().noquote() << "wallpaper restore state has unsupported format; ignoring it";
    return {};
  }

  const QJsonObject outputs = root.value("outputs").toObject();
  for (auto it = outputs.begin(); it != outputs.end(); ++it) {
    if (!it.value().isString()) continue;
    const QString output = it.key();
    const QString id = it.value().toString();
    if (output.isEmpty() || output.size() > 256 ||
        output.trimmed() != output ||
        id.isEmpty() || id.size() > 512) {
      continue;
    }
    state.insert(output, id);
  }
  if (identities && version >= 2 && root.value("identities").isObject()) {
    const QJsonObject storedIdentities = root.value("identities").toObject();
    for (auto it = storedIdentities.begin(); it != storedIdentities.end(); ++it) {
      if (state.contains(it.key()) && it.value().isString() &&
          it.value().toString().startsWith(QStringLiteral("edid:"))) {
        identities->insert(it.key(), it.value().toString());
      }
    }
  }
  return state;
}

bool saveWallpaperState(const QHash<QString, QString> &state,
                        const QHash<QString, QString> &identities, QString *error) {
  QJsonObject outputs;
  QJsonObject storedIdentities;
  for (auto it = state.cbegin(); it != state.cend(); ++it) {
    outputs.insert(it.key(), it.value());
    const QString identity = identities.value(it.key());
    if (!identity.isEmpty()) storedIdentities.insert(it.key(), identity);
  }

  QJsonObject root;
  root.insert("version", 2);
  root.insert("outputs", outputs);
  root.insert("identities", storedIdentities);

  QDir().mkpath(QFileInfo(wallpaperStatePath()).absolutePath());
  QSaveFile file(wallpaperStatePath());
  if (!file.open(QIODevice::WriteOnly)) {
    if (error) *error = file.errorString();
    return false;
  }

  if (file.write(QJsonDocument(root).toJson(QJsonDocument::Compact)) < 0 ||
      !file.commit()) {
    if (error) *error = file.errorString();
    return false;
  }
  return true;
}

QHash<QString, QJsonObject> loadWallpaperProperties() {
  QHash<QString, QJsonObject> stored;
  QFile file(wallpaperPropertiesPath());
  if (!file.exists()) return stored;
  if (!file.open(QIODevice::ReadOnly) || file.size() > 5 * 1024 * 1024) {
    qWarning().noquote() << "wallpaper properties unreadable; ignoring them";
    return {};
  }
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
    qWarning().noquote() << "wallpaper properties corrupt; ignoring them";
    return {};
  }
  const QJsonObject root = document.object();
  if (root.value("version").toInt(-1) != 1 || !root.value("wallpapers").isObject()) {
    qWarning().noquote() << "wallpaper properties have unsupported format; ignoring them";
    return {};
  }
  const QJsonObject wallpapers = root.value("wallpapers").toObject();
  for (auto it = wallpapers.begin(); it != wallpapers.end(); ++it) {
    if (!it.value().isObject()) continue;
    const QString id = it.key().trimmed();
    if (id.isEmpty() || id.size() > 512) continue;
    stored.insert(id, it.value().toObject());
  }
  return stored;
}

bool saveWallpaperProperties(const QHash<QString, QJsonObject> &stored, QString *error) {
  QJsonObject wallpapers;
  for (auto it = stored.cbegin(); it != stored.cend(); ++it) {
    wallpapers.insert(it.key(), it.value());
  }
  QJsonObject root;
  root.insert("version", 1);
  root.insert("wallpapers", wallpapers);
  QDir().mkpath(QFileInfo(wallpaperPropertiesPath()).absolutePath());
  QSaveFile file(wallpaperPropertiesPath());
  if (!file.open(QIODevice::WriteOnly)) {
    if (error) *error = file.errorString();
    return false;
  }
  if (file.write(QJsonDocument(root).toJson(QJsonDocument::Compact)) < 0 || !file.commit()) {
    if (error) *error = file.errorString();
    return false;
  }
  return true;
}

struct ScanResult { QJsonArray items; QStringList watchDirs; QStringList vdfParsePaths; QStringList vdfWatchPaths; QHash<QString,QSet<QString>> watchFilters; };
QString safeChild(const QString &root, const QString &relative) {
  if(relative.isEmpty() || QDir::isAbsolutePath(relative)) return {};
  const QString lexical=QDir::cleanPath(root+"/"+relative);
  if(!isWithin(root,lexical)) return {};
  QFileInfo target(lexical);
  if(target.exists()) { const QString canonical=target.canonicalFilePath(); return !canonical.isEmpty()&&isWithin(root,canonical) ? canonical : QString(); }
  // A missing declared asset (notably Wallpaper Engine scene.json) remains
  // meaningful metadata.  It is safe only if every existing ancestor resolves
  // inside the project root; a broken symlink is never accepted as an ancestor.
  QString ancestor=lexical;
  while(!QFileInfo(ancestor).exists()) {
    QFileInfo probe(ancestor);
    if(probe.isSymLink()) return {};
    const QString parent=probe.absoluteDir().absolutePath();
    if(parent==ancestor) return {};
    ancestor=parent;
  }
  const QString canonicalAncestor=QFileInfo(ancestor).canonicalFilePath();
  return !canonicalAncestor.isEmpty()&&isWithin(root,canonicalAncestor) ? lexical : QString();
}
QString inferType(QString type, const QString &file) { type=type.trimmed().toLower(); if(type=="video"||type=="web"||type=="scene"||type=="application") return type; auto e=QFileInfo(file).suffix().toLower(); if(e=="mp4"||e=="webm"||e=="mkv") return "video"; if(e=="html"||e=="htm") return "web"; return "unknown"; }

// Preview selection only reads image metadata.  Workshop projects often carry
// both the manifest's small thumbnail and a larger preview.* in the item root;
// retaining the largest valid image avoids needlessly upscaling scene-static.
QString largestPreview(const QString &root, const QString &declaredPreview) {
  QSet<QString> candidates;
  const auto addCandidate = [&root, &candidates](const QString &relative) {
    const QString path = safeChild(root, relative);
    if (!path.isEmpty() && QFileInfo(path).isFile()) candidates.insert(path);
  };

  if (!declaredPreview.isEmpty()) addCandidate(declaredPreview);

  QSet<QByteArray> imageFormats;
  for (const QByteArray &format : QImageReader::supportedImageFormats()) {
    imageFormats.insert(format.toLower());
  }
  const QDir itemDir(root);
  const auto files = itemDir.entryInfoList(
      QDir::Files | QDir::Readable | QDir::NoSymLinks, QDir::Name);
  for (const QFileInfo &file : files) {
    // Restrict automatic discovery to formats Qt can inspect.  We still use
    // QImageReader::size below, rather than decoding image pixels.
    if (imageFormats.contains(file.suffix().toLatin1().toLower())) {
      addCandidate(file.fileName());
    }
  }

  QString selected;
  qint64 selectedPixels = -1;
  for (const QString &candidate : candidates) {
    QImageReader reader(candidate);
    const QSize size = reader.size();
    if (!size.isValid()) continue;
    const qint64 pixels = static_cast<qint64>(size.width()) * size.height();
    if (pixels > selectedPixels ||
        (pixels == selectedPixels && (selected.isEmpty() || candidate < selected))) {
      selected = candidate;
      selectedPixels = pixels;
    }
  }
  return selected;
}

QJsonObject projectItem(const QString &root, const QString &projectPath, const QString &id, const QString &source) {
  if(QFileInfo(projectPath).isSymLink()) return {};
  QFile f(projectPath); if(!f.open(QIODevice::ReadOnly)||f.size()>5*1024*1024) return {}; QJsonParseError pe; auto doc=QJsonDocument::fromJson(f.readAll(),&pe); if(pe.error!=QJsonParseError::NoError||!doc.isObject()) return {}; auto p=doc.object();
  auto file=p.value("file").toString(); auto preview=p.value("preview").toString(); auto general=p.value("general").toObject(); auto props=general.value("properties");
  auto sf=safeChild(root,file); if(!file.isEmpty()&&sf.isEmpty()) return {}; auto sp=largestPreview(root,preview);
  QJsonArray tags; for(auto t:p.value("tags").toArray()) if(t.isString()) tags.append(t);
  return {{"id",id},{"title",p.value("title").toString(QFileInfo(root).fileName())},{"type",inferType(p.value("type").toString(),file)},{"file",sf},{"preview",sp},{"tags",tags},{"properties",props.isObject()?props:QJsonValue(QJsonObject{})},{"source",source},{"root",root}};
}
QStringList configuredVdfPaths() {
  QStringList out; auto e=qEnvironmentVariable("ANISPAPER_STEAM_VDF"); if(!e.isEmpty()) out<<e;
  else { const auto home=QDir::homePath(); out<<home+"/.steam/steam/steamapps/libraryfolders.vdf"<<home+"/.local/share/Steam/steamapps/libraryfolders.vdf"; }
  const auto extra=qEnvironmentVariable("ANISPAPER_TEST_EXTRA_VDF"); if(!extra.isEmpty()) out<<extra;
  QStringList lexical;
  for(const auto &path:out) lexical<<QDir::cleanPath(QFileInfo(path).absoluteFilePath());
  lexical.removeDuplicates(); return lexical;
}
QStringList vdfPaths() {
  const auto out=configuredVdfPaths();
  QStringList unique; QSet<QString> identities;
  for(const auto &path:out) { QFileInfo fi(path); if(!fi.exists()||!fi.isFile()) continue; const auto canonical=fi.canonicalFilePath(); const auto identity=filesystemIdentity(canonical); if(canonical.isEmpty()||identity.isEmpty()||identities.contains(identity)) continue; identities.insert(identity); unique<<canonical; }
  return unique;
}
QStringList librariesFromVdf(const QString &vdf) {
  QFile f(vdf); if(!f.open(QIODevice::ReadOnly)||f.size()>16*1024*1024) return {}; QString t=QString::fromUtf8(f.readAll()); QStringList out;
  QRegularExpression rx("\\\"path\\\"\\s*\\\"((?:\\\\.|[^\\\"])*)\\\"",QRegularExpression::CaseInsensitiveOption); auto it=rx.globalMatch(t); while(it.hasNext()) { auto s=it.next().captured(1); s.replace("\\\\","\\"); auto c=canonicalDir(s); if(!c.isEmpty()&&!out.contains(c)) out<<c; }
  auto steamapps=QFileInfo(vdf).absoluteDir().absolutePath(); auto lib=QFileInfo(steamapps).absoluteDir().absolutePath(); auto c=canonicalDir(lib); if(!c.isEmpty()&&!out.contains(c)) out.prepend(c); return out;
}
void addMissingContentWatch(const QString &library, ScanResult &r) {
  QString current=library;
  const QStringList components{"steamapps","workshop","content","431960"};
  for(const auto &component:components) {
    const QString next=current+"/"+component;
    if(QFileInfo(next).isDir()) { const auto canonical=canonicalDir(next); if(canonical.isEmpty()) return; current=canonical; continue; }
    const auto ancestor=canonicalDir(current); if(ancestor.isEmpty()) return;
    r.watchDirs<<ancestor; r.watchFilters[ancestor].insert(component); return;
  }
}
void addMissingPathWatch(const QString &target, QStringList &watchDirs, QHash<QString,QSet<QString>> &filters) {
  QString probe=QDir::cleanPath(QFileInfo(target).absoluteFilePath());
  QString child=QFileInfo(probe).fileName();
  while(!QFileInfo(probe).exists()) { const QString parent=QFileInfo(probe).absoluteDir().absolutePath(); if(parent==probe) return; child=QFileInfo(probe).fileName(); probe=parent; }
  const auto ancestor=canonicalDir(probe); if(ancestor.isEmpty()||child.isEmpty()) return;
  watchDirs<<ancestor; filters[ancestor].insert(child);
}
// --- F6 SDDM + F7 Steam helpers (fail-closed; no contract renames) ---------
QString sddmConfigDir() { return configHome()+"/anispaper"; }

bool copyRecursive(const QString &src, const QString &dst) {
  QDir source(src);
  if (!source.exists()) return false;
  if (!QDir().mkpath(dst)) return false;
  const auto entries = source.entryInfoList(
      QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::NoSymLinks);
  for (const auto &entry : entries) {
    const QString target = dst + "/" + entry.fileName();
    if (entry.isDir()) {
      if (!copyRecursive(entry.absoluteFilePath(), target)) return false;
    } else if (!QFile::copy(entry.absoluteFilePath(), target)) {
      return false;
    }
  }
  return true;
}

// Lee el tema SDDM activo sin privilegios; breeze es el default de KDE.
QString activeSddmThemeDir() {
  QString current;
  const QStringList confDirs{"/etc/sddm.conf.d", "/usr/lib/sddm/sddm.conf.d"};
  const QRegularExpression rx(QStringLiteral("^\\s*Current\\s*=\\s*(\\S+)"),
                              QRegularExpression::CaseInsensitiveOption);
  for (const auto &dirPath : confDirs) {
    QDir dir(dirPath);
    const auto files = dir.entryInfoList({"*.conf"}, QDir::Files, QDir::Name);
    for (const auto &file : files) {
      QFile f(file.absoluteFilePath());
      if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
      while (!f.atEnd()) {
        const auto match = rx.match(QString::fromUtf8(f.readLine()));
        if (match.hasMatch()) current = match.captured(1);
      }
    }
  }
  if (current.isEmpty()) current = QStringLiteral("breeze");
  current = QFileInfo(current).fileName();  // no path traversal
  const QString dir = "/usr/share/sddm/themes/" + current;
  return QFileInfo(dir).isDir() ? dir : QString();
}

QString resolveSddmHelper() {
  const auto env = qEnvironmentVariable("ANISPAPER_SDDM_HELPER");
  QStringList candidates;
  if (!env.isEmpty()) candidates << env;
  candidates << QCoreApplication::applicationDirPath() + "/anispaper-sddm-install"
             << QDir::homePath() + "/.local/libexec/anispaper/anispaper-sddm-install"
             << QStringLiteral("/usr/local/libexec/anispaper/anispaper-sddm-install")
             << QCoreApplication::applicationDirPath() + "/../tools/sddm/anispaper-sddm-install";
  for (const auto &candidate : candidates) {
    const QString canonical = QFileInfo(candidate).canonicalFilePath();
    if (!canonical.isEmpty() && QFileInfo(canonical).isExecutable()) return canonical;
  }
  return {};
}

ScanResult scan(const Settings &settings) {
  ScanResult r; QSet<QString> ids, projectFiles, contentRoots;
  // A user may add a Steam workshop subtree as a custom folder (including via
  // the steam-import link).  ID-only de-duplication then exposed both
  // custom:<hash> and steam:<workshopId> for the same canonical project.
  // Keep this index only for manifest-backed projects: loose custom videos
  // intentionally share their containing custom-folder root.
  QHash<QString, int> projectIndexByRoot;
  auto append=[&](QJsonObject x){ if(!x.isEmpty()&&!ids.contains(x.value("id").toString())) { ids.insert(x.value("id").toString()); if(!x.value("file").toString().isEmpty()) projectFiles.insert(x.value("file").toString()); r.items.append(x); } };
  auto appendProject=[&](QJsonObject x) {
    if (x.isEmpty()) return;
    const QString root = x.value("root").toString();
    if (root.isEmpty()) return;
    const auto existing = projectIndexByRoot.constFind(root);
    if (existing != projectIndexByRoot.cend()) {
      const QJsonObject prior = r.items.at(*existing).toObject();
      // Steam's stable Workshop ID is the public identity when a physical
      // project appears through both discovery paths.  This branch also keeps
      // the contract true if scan ordering changes later.
      if (x.value("source").toString() == "steam" &&
          prior.value("source").toString() != "steam") {
        ids.remove(prior.value("id").toString());
        ids.insert(x.value("id").toString());
        r.items[*existing] = x;
      }
      return;
    }
    if (ids.contains(x.value("id").toString())) return;
    ids.insert(x.value("id").toString());
    if(!x.value("file").toString().isEmpty()) projectFiles.insert(x.value("file").toString());
    projectIndexByRoot.insert(root, r.items.size());
    r.items.append(x);
  };
  r.vdfWatchPaths=configuredVdfPaths();
  for(const auto&vdf:vdfPaths()) { if(!QFileInfo::exists(vdf)) continue; r.vdfParsePaths<<vdf; for(const auto&lib:librariesFromVdf(vdf)) { QString content=lib+"/steamapps/workshop/content/431960"; auto cc=canonicalDir(content); if(cc.isEmpty()) { addMissingContentWatch(lib,r); continue; } if(contentRoots.contains(cc)) continue; contentRoots.insert(cc); r.watchDirs<<cc; QDir d(cc); for(auto n:d.entryList(QDir::Dirs|QDir::NoDotAndDotDot,QDir::Name)) { if(!n.contains(QRegularExpression("^\\d+$"))) continue; const QFileInfo entry(cc+"/"+n); if(entry.isSymLink()) continue; auto root=canonicalDir(entry.absoluteFilePath()); if(root.isEmpty()||!isWithin(cc,root)||canonicalDir(QFileInfo(root).absolutePath())!=cc) continue; r.watchDirs<<root; auto project=root+"/project.json"; if(QFileInfo(project).isFile()) appendProject(projectItem(root,project,"steam:"+n,"steam")); } } }
  for(const auto&custom:settings.customFolders) { auto root=canonicalDir(custom); if(root.isEmpty()) continue; r.watchDirs<<root; QDirIterator dirs(root,QDir::Dirs|QDir::NoDotAndDotDot,QDirIterator::Subdirectories); while(dirs.hasNext()) { auto d=canonicalDir(dirs.next()); if(!d.isEmpty()&&isWithin(root,d))r.watchDirs<<d; } QDirIterator it(root,{"project.json"},QDir::Files,QDirIterator::Subdirectories); while(it.hasNext()) { auto pj=it.next(); auto pRoot=canonicalDir(QFileInfo(pj).absolutePath()); if(!pRoot.isEmpty()&&isWithin(root,pRoot)) { r.watchDirs<<pRoot; appendProject(projectItem(pRoot,pj,hashId("custom:",pRoot),"custom")); } } QDirIterator videos(root,{"*.mp4","*.webm","*.mkv"},QDir::Files,QDirIterator::Subdirectories); while(videos.hasNext()) { auto f=videos.next(); auto cf=QFileInfo(f).canonicalFilePath(); if(cf.isEmpty()||!isWithin(root,cf)||projectFiles.contains(cf)) continue; append(QJsonObject{{"id",hashId("custom:",cf)},{"title",QFileInfo(cf).completeBaseName()},{"type","video"},{"file",cf},{"preview",QString()},{"tags",QJsonArray{}},{"properties",QJsonObject{}},{"source","custom"},{"root",root}}); } }
  r.watchDirs.removeDuplicates(); r.vdfParsePaths.removeDuplicates(); r.vdfWatchPaths.removeDuplicates(); return r;
}

class Watcher : public QObject {
 public:
  struct Update { bool armedChanged=false; int failures=0; };
  struct Record { QString path; QSet<QString> childFilters; };
  explicit Watcher(std::function<void()> changed, QObject *parent=nullptr):QObject(parent), changed_(std::move(changed)) { fd_=inotify_init1(IN_NONBLOCK|IN_CLOEXEC); if(fd_>=0) notifier_=new QSocketNotifier(fd_,QSocketNotifier::Read,this), connect(notifier_,&QSocketNotifier::activated,this,&Watcher::read); timer_.setSingleShot(true); timer_.setInterval(500); connect(&timer_,&QTimer::timeout,this,[this]{changed_();}); }
  ~Watcher(){ if(fd_>=0) ::close(fd_); }
  Update setPaths(const QStringList &paths, const QHash<QString,QSet<QString>> &requestedFilters={}) { Update result; if(fd_<0)return result; QHash<QString,QSet<QString>> wanted; QHash<QString,QString> canonicalForIdentity; for(const auto &raw:paths) { QFileInfo fi(raw); const auto canonical=fi.canonicalFilePath(); const auto identity=canonical.isEmpty()?QString():filesystemIdentity(canonical); if(canonical.isEmpty()||identity.isEmpty()) continue; const auto filters=requestedFilters.value(canonical); if(canonicalForIdentity.contains(identity)) { const auto chosen=canonicalForIdentity.value(identity); if(filters.isEmpty()) wanted[chosen].clear(); else if(!wanted.value(chosen).isEmpty()) wanted[chosen].unite(filters); continue; } canonicalForIdentity.insert(identity,canonical); wanted.insert(canonical,filters); } for(auto it=paths_.begin();it!=paths_.end();) { if(!wanted.contains(it.value().path)) { if(inotify_rm_watch(fd_,it.key())==0) { suppress_.insert(it.key()); result.armedChanged=true; } it=paths_.erase(it); } else { it.value().childFilters=wanted.value(it.value().path); ++it; } } QStringList toAdd; for(auto it=wanted.cbegin();it!=wanted.cend();++it) { bool exists=false; for(const auto &record:paths_) if(record.path==it.key()){exists=true;break;} if(!exists) toAdd<<it.key(); } const int delay=qEnvironmentVariableIntValue("ANISPAPER_TEST_DELAY_BEFORE_WATCH_MS"); if(!toAdd.isEmpty()&&delay>0) { const QString marker=qEnvironmentVariable("ANISPAPER_TEST_WATCH_ARM_MARKER"); if(!marker.isEmpty()) { QFile f(marker); if(f.open(QIODevice::WriteOnly)) f.write("arming\n"); } QThread::msleep(static_cast<unsigned long>(delay)); } constexpr uint32_t m=IN_CREATE|IN_DELETE|IN_MOVED_TO|IN_MOVED_FROM|IN_CLOSE_WRITE|IN_IGNORED|IN_DELETE_SELF|IN_MOVE_SELF; for(const auto&p:toAdd) { auto b=p.toUtf8(); int wd=inotify_add_watch(fd_,b.constData(),m); if(wd>=0) { if(paths_.contains(wd)) { /* Same kernel object/WD: retain the established canonical mapping. */ } else { paths_.insert(wd,{p,wanted.value(p)}); result.armedChanged=true; } } else ++result.failures; } lastFailures_=result.failures; return result; }
  bool active() const { return fd_>=0; }
  int watchCount() const { return paths_.size(); }
  int failures() const { return lastFailures_; }
 private:
  void read(){ char buf[8192]; bool changed=false; ssize_t n; while((n=::read(fd_,buf,sizeof(buf)))>0) { for(char *p=buf;p<buf+n;) { auto *e=reinterpret_cast<inotify_event*>(p); const bool ignored=e->mask&IN_IGNORED; const bool own=ignored&&suppress_.contains(e->wd); const auto record=paths_.value(e->wd); bool relevant=true; if(e->len>0&&!record.childFilters.isEmpty()) { const QByteArray rawName(e->name,static_cast<int>(e->len)); const QString name=QString::fromUtf8(rawName.constData(),rawName.indexOf('\0')); relevant=record.childFilters.contains(name); } if(ignored) { if(own) suppress_.remove(e->wd); else paths_.remove(e->wd); } if(relevant&&!own) changed=true; p+=sizeof(inotify_event)+e->len; } } if(changed) timer_.start(); }
  int fd_=-1; QSocketNotifier *notifier_{}; QHash<int,Record> paths_; QSet<int> suppress_; QTimer timer_; std::function<void()> changed_; int lastFailures_=0;
};

// Session-bus surface for the KWin script in packaging/kwin.  KWin exposes no
// window-state protocol to ordinary Wayland clients (neither
// zwlr_foreign_toplevel_management nor org_kde_plasma_window_management reach
// non-plasmashell clients, and /KWin's queryWindowInfo is interactive), so the
// only supported path is a script running inside the compositor that calls us
// back.  The surface is deliberately minimal: output names only -- no window
// titles, no geometry, nothing that could identify what the user is running.
class GamingDbusAdaptor : public QObject {
  Q_OBJECT
  Q_CLASSINFO("D-Bus Interface", "org.anispaper.Gaming")

 public:
  explicit GamingDbusAdaptor(RendererManager *renderers, QObject *parent = nullptr)
      : QObject(parent), renderers_(renderers) {}

 public slots:
  // Names of the outputs whose wallpaper is currently covered; empty list
  // means nothing is covered.  Per-output so a fullscreen window on one screen
  // leaves the other screen's wallpaper running.
  void setCoveredOutputs(const QStringList &outputs) {
    if (!renderers_) return;
    // The KWin watcher is supported on Wayland. On X11, ignore stale or
    // unavailable watcher reports so an old fullscreen state cannot freeze
    // every live wallpaper after a session switch.
    if (graphicalSessionType() == QStringLiteral("x11")) {
      renderers_->setCoveredOutputs({});
      return;
    }
    renderers_->setCoveredOutputs(outputs);
  }

  // KWin's QJSEngine callDBus marshals JS arrays as QVariantList (av) rather
  // than QStringList (as), which does not match the slot above.  Accepting a
  // comma-separated string keeps the wire signature an unambiguous D-Bus "s".
  void setCoveredOutputsCsv(const QString &outputsCsv) {
    QStringList outputs;
    for (const QString &part : outputsCsv.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
      const QString trimmed = part.trimmed();
      if (!trimmed.isEmpty() && !outputs.contains(trimmed)) outputs << trimmed;
    }
    setCoveredOutputs(outputs);
  }

 private:
  RendererManager *renderers_ = nullptr;
};

class Daemon;
struct Client { QLocalSocket *socket{}; QByteArray in; bool subscribed=false; qint64 queued=0; };
class Daemon : public QObject {
 public:
  Daemon() : watcher_([this] { refreshAsync(); }, this) {
    renderers_ = &RendererManager::instance(this);
    connect(renderers_, &RendererManager::wallpaperActive, this,
            [this](const QJsonObject &event) {
              const QString output = event.value("output").toString();
              const QString wallpaperId = event.value("id").toString();
              if (!output.isEmpty() && !wallpaperId.isEmpty()) {
                savedWallpapers_.insert(output, wallpaperId);
                const QString identity = stableOutputIdentity(output);
                if (identity.isEmpty()) savedWallpaperIdentities_.remove(output);
                else savedWallpaperIdentities_.insert(output, identity);
                QString stateError;
                if (!saveWallpaperState(savedWallpapers_, savedWallpaperIdentities_, &stateError)) {
                  qWarning().noquote()
                      << "could not save wallpaper restore state:" << stateError;
                }
              }
              broadcast("wallpaper.active", event);
            });
    connect(renderers_, &RendererManager::wallpaperStopped, this,
            [this](const QJsonObject &event) {
              const QString output = event.value("output").toString();
              const QString reason = event.value("reason").toString();
              if (reason == QStringLiteral("stopped") && !output.isEmpty()) {
                if (savedWallpapers_.remove(output) > 0) {
                  savedWallpaperIdentities_.remove(output);
                  QString stateError;
                  if (!saveWallpaperState(savedWallpapers_, savedWallpaperIdentities_, &stateError)) {
                    qWarning().noquote()
                        << "could not save wallpaper restore state:" << stateError;
                  }
                }
              }
              broadcast("wallpaper.stopped", event);
            });
    connect(renderers_, &RendererManager::wallpaperCrash, this,
            [this](const QJsonObject &event) { broadcast("wallpaper.crashed", event); });
    connect(renderers_, &RendererManager::wallpaperSafeMode, this,
            [this](const QJsonObject &event) { broadcast("wallpaper.safeMode", event); });
    settings_ = store_.load();
    renderers_->setGamingMode(settings_.gamingMode);
    renderers_->setGamingBlacklist(settings_.gamingBlacklist);
    renderers_->setPauseOnCover(settings_.pauseOnCover);
    savedWallpapers_ = loadWallpaperState(&savedWallpaperIdentities_);
    propertyOverrides_ = loadWallpaperProperties();
    backend_ = detectCurrentDesktopBackend(isKwinServiceRegistered());
    qInfo().noquote() << "ANISPAPER_BACKEND presentation=" << backend_.presentationName
                      << "compositor=" << backend_.compositorName
                      << "hyprlandIpc=" << backend_.hasHyprlandIpc;
    registerGamingBus();
    QTimer::singleShot(0, this, [this] { syncOcclusionWatcher(); });
    refreshAsync();
  }

  ~Daemon() {
    stopLayerShellClient();
    if (hyprlandWatcher_) hyprlandWatcher_->stop();
    unloadKwinOcclusionScript();
    // Disconnect callbacks first: a shutdown abort must not run the normal
    // disconnected lambda after the Client record has been reclaimed.
    for (auto *client : clients_) {
      QObject::disconnect(client->socket, nullptr, this, nullptr);
      client->socket->abort();
      delete client->socket;
      delete client;
    }
    clients_.clear();
    pool_.waitForDone();
    cleanSocket();
  }

  bool start(QString *error) {
    if (runtimeDir().isEmpty()) {
      *error = "XDG_RUNTIME_DIR is required";
      return false;
    }
    QDir().mkpath(runtimeDir());
    const auto path = socketPath();
    struct stat existing {};
    if (lstat(path.toUtf8().constData(), &existing) == 0) {
      if (!S_ISSOCK(existing.st_mode) || existing.st_uid != geteuid()) {
        *error = "refusing unsafe existing socket path";
        return false;
      }
      inodeDev_ = existing.st_dev;
      inode_ = existing.st_ino;
      QLocalSocket probe;
      probe.connectToServer(path);
      if (probe.waitForConnected(150)) {
        *error = "anispaper daemon already active";
        return false;
      }
      if (::unlink(path.toUtf8().constData()) != 0) {
        *error = QString::fromLocal8Bit(strerror(errno));
        return false;
      }
    }
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    if (!server_.listen(path)) {
      *error = server_.errorString();
      return false;
    }
    struct stat ours {};
    if (lstat(path.toUtf8().constData(), &ours) == 0) {
      inodeDev_ = ours.st_dev;
      inode_ = ours.st_ino;
      chmod(path.toUtf8().constData(), S_IRUSR | S_IWUSR);
    }
    connect(&server_, &QLocalServer::newConnection, this, &Daemon::accept);
    return true;
  }

  void refreshAsync() {
    if (scanning_) {
      queuedRefresh_ = true;
      return;
    }
    scanning_ = true;
    ++generation_;
    const Settings copy = settings_;
    QPointer<Daemon> self(this);
    pool_.start([self, copy] {
      auto result = scan(copy);
      if (self) {
        QMetaObject::invokeMethod(
            self,
            [self, result = std::move(result)]() mutable {
              if (!self) return;
              self->applyScan(std::move(result));
              self->scanning_ = false;
              if (self->queuedRefresh_) {
                self->queuedRefresh_ = false;
                self->refreshAsync();
              }
            },
            Qt::QueuedConnection);
      }
    });
  }
 private:
  // Best-effort: the daemon's own JSON-RPC socket remains its contract, so a
  // missing or busy session bus is logged and ignored rather than fatal.  When
  // registration fails the fullscreen watcher simply never reports, and Gaming
  // Mode falls back to Steam process detection alone.
  void registerGamingBus() {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
      qInfo().noquote() << "ANISPAPER_GAMING_BUS unavailable: no session bus;"
                        << "fullscreen pause disabled";
      return;
    }
    gamingAdaptor_ = new GamingDbusAdaptor(renderers_, this);
    if (!bus.registerObject(QStringLiteral("/Gaming"), gamingAdaptor_,
                            QDBusConnection::ExportAllSlots)) {
      qWarning().noquote() << "ANISPAPER_GAMING_BUS could not export /Gaming";
      return;
    }
    if (!bus.registerService(QStringLiteral("org.anispaper.Daemon"))) {
      qWarning().noquote()
          << "ANISPAPER_GAMING_BUS could not own org.anispaper.Daemon"
          << bus.lastError().message();
      return;
    }
    gamingBusOwned_ = true;
    qInfo().noquote() << "ANISPAPER_GAMING_BUS ready on org.anispaper.Daemon /Gaming";
    if (!kwinWatcher_) {
      kwinWatcher_ = new QDBusServiceWatcher(
          QStringLiteral("org.kde.KWin"), bus,
          QDBusServiceWatcher::WatchForRegistration, this);
      connect(kwinWatcher_, &QDBusServiceWatcher::serviceRegistered, this,
              [this](const QString &) { syncOcclusionWatcher(); });
    }
  }

  static bool isKwinServiceRegistered() {
    QDBusConnection bus = QDBusConnection::sessionBus();
    return bus.isConnected() && bus.interface() &&
           bus.interface()->isServiceRegistered(QStringLiteral("org.kde.KWin"));
  }

  static QString resolveLayerClientBinary() {
    const QString envPath = qEnvironmentVariable("ANISPAPER_LAYER_CLIENT_BIN").trimmed();
    if (!envPath.isEmpty()) {
      return QFileInfo(envPath).isFile() ? envPath : QString();
    }
    QStringList dirs;
    if (QCoreApplication::instance()) {
      dirs << QCoreApplication::applicationDirPath();
    }
#ifdef ANISPAPER_BUILD_BIN_DIR
    dirs << QStringLiteral(ANISPAPER_BUILD_BIN_DIR);
#endif
#ifdef ANISPAPER_INSTALL_BIN_DIR
    dirs << QStringLiteral(ANISPAPER_INSTALL_BIN_DIR);
#endif
    dirs.removeDuplicates();
    for (const QString &dir : dirs) {
      if (dir.isEmpty()) continue;
      const QString candidate = dir + QStringLiteral("/anis-paper-layer");
      if (QFileInfo(candidate).isFile()) return candidate;
    }
    return {};
  }

  bool isLayerShellClientRunning() const {
    return layerClient_ && layerClient_->state() != QProcess::NotRunning;
  }

  bool ensureLayerShellClient(QString *error = nullptr) {
    if (backend_.presentation != PresentationBackend::LayerShell) return true;
    if (isLayerShellClientRunning()) return true;

    const QString bin = resolveLayerClientBinary();
    if (bin.isEmpty()) {
      if (error) {
        *error = QStringLiteral("anis-paper-layer binary not found for wlr-layer-shell backend");
      }
      return false;
    }

    if (!layerClient_) {
      layerClient_ = new QProcess(this);
      layerClient_->setProcessChannelMode(QProcess::ForwardedErrorChannel);
      layerClient_->setChildProcessModifier([] {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
      });
      connect(layerClient_, &QProcess::finished, this,
              [this](int exitCode, QProcess::ExitStatus exitStatus) {
                if (shuttingDown_) return;
                qWarning().noquote()
                    << "ANISPAPER_LAYER client exited code=" << exitCode
                    << "status=" << static_cast<int>(exitStatus);
                if (backend_.presentation == PresentationBackend::LayerShell &&
                    !savedWallpapers_.isEmpty()) {
                  QTimer::singleShot(2000, this, [this] {
                    if (!shuttingDown_) ensureLayerShellClient();
                  });
                }
              });
    }

    layerClient_->start(bin, {});
    if (!layerClient_->waitForStarted(3000)) {
      if (error) {
        *error = QStringLiteral("failed to start anis-paper-layer: ") +
                 layerClient_->errorString();
      }
      return false;
    }
    qInfo().noquote() << "ANISPAPER_LAYER started" << bin
                      << "pid=" << layerClient_->processId();
    return true;
  }

  void stopLayerShellClient() {
    shuttingDown_ = true;
    if (!layerClient_) return;
    QObject::disconnect(layerClient_, nullptr, this, nullptr);
    if (layerClient_->state() != QProcess::NotRunning) {
      layerClient_->terminate();
      if (!layerClient_->waitForFinished(1500)) {
        layerClient_->kill();
        layerClient_->waitForFinished(1000);
      }
    }
    delete layerClient_;
    layerClient_ = nullptr;
  }

  void syncOcclusionWatcher() {
    if (backend_.presentation == PresentationBackend::LayerShell) {
      if (!settings_.pauseOnCover || !backend_.hasHyprlandIpc) {
        if (hyprlandWatcher_) hyprlandWatcher_->stop();
        renderers_->setCoveredOutputs({});
        return;
      }
      if (!hyprlandWatcher_) {
        hyprlandWatcher_ = new HyprlandOcclusionWatcher(this);
        connect(hyprlandWatcher_, &HyprlandOcclusionWatcher::coveredOutputsChanged,
                this, [this](const QStringList &outputs) {
                  qInfo().noquote() << "ANISPAPER_HYPRLAND_OCCLUSION covered=["
                                    << outputs.join(QLatin1Char(',')) << "]";
                  renderers_->setCoveredOutputs(outputs);
                });
      }
      hyprlandWatcher_->start();
      qInfo().noquote() << "ANISPAPER_HYPRLAND_OCCLUSION active on"
                        << hyprlandWatcher_->socketDir();
      return;
    }
    syncKwinOcclusionScript();
  }

  static QString findKwinOcclusionScriptPath() {
    const QString rel = QStringLiteral("kwin/scripts/anispaper-fullscreen/contents/code/main.js");
    const QString located = QStandardPaths::locate(QStandardPaths::GenericDataLocation, rel);
    if (!located.isEmpty() && QFileInfo::exists(located)) return located;
#ifdef ANISPAPER_INSTALL_DATA_DIR
    const QString installed = QStringLiteral(ANISPAPER_INSTALL_DATA_DIR "/") + rel;
    if (QFileInfo::exists(installed)) return installed;
#endif
    const QString local = QDir::homePath() + QStringLiteral("/.local/share/") + rel;
    if (QFileInfo::exists(local)) return local;
    return {};
  }

  void unloadKwinOcclusionScript() {
    if (backend_.presentation != PresentationBackend::Plasma) return;
    if (!gamingBusOwned_ || graphicalSessionType() != QStringLiteral("wayland")) return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || !bus.interface() ||
        !bus.interface()->isServiceRegistered(QStringLiteral("org.kde.KWin"))) {
      return;
    }
    QDBusInterface scripting(QStringLiteral("org.kde.KWin"), QStringLiteral("/Scripting"),
                             QStringLiteral("org.kde.kwin.Scripting"), bus);
    if (!scripting.isValid()) return;
    scripting.call(QStringLiteral("unloadScript"), QStringLiteral("anispaper-fullscreen"));
  }

  void syncKwinOcclusionScript() {
    if (!gamingBusOwned_ || graphicalSessionType() != QStringLiteral("wayland")) return;
    if (!settings_.pauseOnCover) {
      unloadKwinOcclusionScript();
      renderers_->setCoveredOutputs({});
      return;
    }
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || !bus.interface() ||
        !bus.interface()->isServiceRegistered(QStringLiteral("org.kde.KWin"))) {
      return;
    }
    const QString scriptPath = findKwinOcclusionScriptPath();
    if (scriptPath.isEmpty()) {
      qInfo().noquote() << "ANISPAPER_OCCLUSION KWin script not installed; skipping auto-load";
      return;
    }
    QDBusInterface scripting(QStringLiteral("org.kde.KWin"), QStringLiteral("/Scripting"),
                             QStringLiteral("org.kde.kwin.Scripting"), bus);
    if (!scripting.isValid()) return;
    // Always reload so daemon restarts receive an immediate covered-outputs
    // snapshot and pick up any newly installed version of main.js.
    scripting.call(QStringLiteral("unloadScript"), QStringLiteral("anispaper-fullscreen"));
    const QDBusReply<int> loaded = scripting.call(
        QStringLiteral("loadScript"), scriptPath, QStringLiteral("anispaper-fullscreen"));
    if (!loaded.isValid() || loaded.value() < 0) {
      qWarning().noquote() << "ANISPAPER_OCCLUSION could not load KWin script"
                           << scriptPath << loaded.error().message();
      return;
    }
    QDBusInterface scriptObject(
        QStringLiteral("org.kde.KWin"),
        QStringLiteral("/Scripting/Script%1").arg(loaded.value()),
        QStringLiteral("org.kde.kwin.Script"), bus);
    if (!scriptObject.isValid()) {
      qWarning().noquote() << "ANISPAPER_OCCLUSION could not bind KWin script object"
                           << loaded.value();
      return;
    }
    scriptObject.call(QStringLiteral("run"));
    qInfo().noquote() << "ANISPAPER_OCCLUSION KWin script active from" << scriptPath;
  }

  void applyScan(ScanResult result) {
    QList<QJsonValue> ordered;
    for (const auto &value : result.items) ordered << value;
    std::sort(ordered.begin(), ordered.end(), [](const QJsonValue &left,
                                                  const QJsonValue &right) {
      return left.toObject().value("id").toString() <
             right.toObject().value("id").toString();
    });
    result.items = QJsonArray{};
    for (const auto &value : ordered) result.items.append(value);

    QHash<QString, QByteArray> oldItems;
    QHash<QString, QByteArray> newItems;
    for (const auto value : catalog_) {
      oldItems.insert(value.toObject().value("id").toString(),
                      QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
    }
    for (const auto value : result.items) {
      newItems.insert(value.toObject().value("id").toString(),
                      QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
    }
    QJsonArray added;
    QJsonArray removed;
    for (auto it = newItems.cbegin(); it != newItems.cend(); ++it) {
      if (!oldItems.contains(it.key()) || oldItems.value(it.key()) != it.value()) {
        added.append(it.key());
      }
    }
    for (auto it = oldItems.cbegin(); it != oldItems.cend(); ++it) {
      if (!newItems.contains(it.key()) || newItems.value(it.key()) != it.value()) {
        removed.append(it.key());
      }
    }
    catalog_ = result.items;
    QStringList watchPaths = result.watchDirs;
    auto filters = result.watchFilters;
    for (const auto &vdf : result.vdfWatchPaths) {
      const auto parent = canonicalDir(QFileInfo(vdf).absolutePath());
      if (!parent.isEmpty()) {
        watchPaths << parent;
        filters[parent].insert(QFileInfo(vdf).fileName());
      } else {
        addMissingPathWatch(vdf, watchPaths, filters);
      }
      if (QFileInfo(vdf).isFile()) watchPaths << vdf;
    }
    const auto update = watcher_.setPaths(watchPaths, filters);
    if (update.armedChanged) {
      QTimer::singleShot(75, this, [this] { refreshAsync(); });
    }
    if (!added.isEmpty() || !removed.isEmpty()) {
      broadcast("catalog.changed", {{"added", added}, {"removed", removed}});
    }
    if (!restoreScheduled_ && !savedWallpapers_.isEmpty()) {
      restoreScheduled_ = true;
      QTimer::singleShot(1000, this, [this] { restoreSavedWallpapers(); });
    }
  }

  void scheduleWallpaperRestoreRetry() {
    if (restoreAttempt_ >= 20) {
      qWarning().noquote()
          << "wallpaper boot restore stopped after" << restoreAttempt_
          << "attempts; saved assignments are kept";
      return;
    }

    ++restoreAttempt_;
    const int delayMs = qMin(5000, 750 + restoreAttempt_ * 250);
    QTimer::singleShot(delayMs, this, [this] { restoreSavedWallpapers(); });
  }

  void restoreSavedWallpapers() {
    if (savedWallpapers_.isEmpty()) return;

    const QJsonArray outputs = listSessionOutputs();
    if (outputs.isEmpty()) {
      scheduleWallpaperRestoreRetry();
      return;
    }

    int pending = 0;
    const QHash<QString, QString> assignments = savedWallpapers_;
    for (auto it = assignments.cbegin(); it != assignments.cend(); ++it) {
      const QString savedOutput = it.key();
      const QString wallpaperId = it.value();

      QString output = PlasmaWallpaperActivator::connectedOutputIdentity(savedOutput, outputs);
      if (output.isEmpty()) {
        const QString wantedIdentity = savedWallpaperIdentities_.value(savedOutput);
        if (!wantedIdentity.isEmpty()) {
          QString candidate;
          int matches = 0;
          for (const QJsonValue &value : outputs) {
            const QJsonObject monitor = value.toObject();
            if (monitor.value(QStringLiteral("identity")).toString() != wantedIdentity) continue;
            candidate = monitor.value(QStringLiteral("name")).toString();
            ++matches;
          }
          if (matches == 1) output = candidate;
        }
      }
      if (output.isEmpty()) {
        ++pending;
        continue;
      }

      // Si el usuario ya aplicó algo durante el login, no lo pisamos.
      if (!renderers_->wallpaperId(output).isEmpty()) continue;

      // A connector can be announced before its CURRENT physical mode arrives.
      // Keep the assignment pending instead of launching a permanent VGA child.
      QJsonObject physicalMode;
      for (const QJsonValue &value : outputs) {
        const QJsonObject monitor = value.toObject();
        if (monitor.value(QStringLiteral("name")).toString() == output) {
          physicalMode = monitor.value(QStringLiteral("physicalSize")).toObject();
          break;
        }
      }
      if (physicalMode.value(QStringLiteral("width")).toInt() <= 0 ||
          physicalMode.value(QStringLiteral("height")).toInt() <= 0) {
        ++pending;
        continue;
      }

      const QJsonObject item = catalogItem(wallpaperId);
      if (item.isEmpty()) {
        ++pending;
        qWarning().noquote()
            << "boot restore: wallpaper not in catalog yet:"
            << wallpaperId << "for" << output;
        continue;
      }

      RendererOptions options{qBound(1, settings_.fpsCap, 60),
                              settings_.defaultVolume,
                              settings_.wallpaperScaleMode};

      const bool usePlasma = backend_.presentation == PresentationBackend::Plasma;
      PlasmaActivationPlan plasmaPlan;
      std::optional<PlasmaDbusTransport> plasmaTransport;
      std::optional<PlasmaWallpaperActivator> plasmaActivator;
      if (usePlasma) {
        // IMPORTANT: boot restore must follow the same Plasma activation path as
        // wallpaper.apply. Starting only the renderer leaves Plasma's wallpaper
        // containment/output mapping stale, which can shift/crop the Scene.
        plasmaTransport.emplace();
        plasmaActivator.emplace(&*plasmaTransport);

        QString plasmaError;
        if (!plasmaActivator->preflight(output, options.scaleMode,
                                        &plasmaPlan, &plasmaError)) {
          ++pending;
          qWarning().noquote()
              << "boot restore Plasma preflight failed for" << output
              << wallpaperId << ":" << plasmaError;
          continue;
        }

        if (!PlasmaWallpaperActivator::mappingsMatchOutputs(
                plasmaPlan.mappingsBefore, outputs, &plasmaError)) {
          ++pending;
          qWarning().noquote()
              << "boot restore Plasma output mapping not ready for" << output
              << wallpaperId << ":" << plasmaError;
          continue;
        }
      } else {
        QString layerError;
        if (!ensureLayerShellClient(&layerError)) {
          ++pending;
          qWarning().noquote()
              << "boot restore layer-shell client failed for" << output
              << wallpaperId << ":" << layerError;
          continue;
        }
      }

      QString restoreError;
      int restoreCode = -32001;
      if (!renderers_->apply(item, output, options, &restoreError, &restoreCode)) {
        ++pending;
        qWarning().noquote()
            << "boot restore renderer failed for" << output << wallpaperId
            << "(" << restoreCode << "):" << restoreError;
        continue;
      }

      if (plasmaActivator) {
        QString plasmaError;
        if (!plasmaActivator->commit(plasmaPlan, &plasmaError)) {
          // Keep the persisted assignment even though the transient renderer must
          // be stopped. wallpaperStopped is synchronous in this process, so save
          // the assignment again after stop().
          renderers_->stop(output);
          savedWallpapers_.insert(savedOutput, wallpaperId);
          QString stateError;
          if (!saveWallpaperState(savedWallpapers_, savedWallpaperIdentities_, &stateError)) {
            qWarning().noquote()
                << "could not preserve boot restore state after Plasma failure:"
                << stateError;
          }

          ++pending;
          qWarning().noquote()
              << "boot restore Plasma commit failed for" << output
              << wallpaperId << ":" << plasmaError;
          continue;
        }
      }

      if (output != savedOutput) {
        savedWallpapers_.remove(savedOutput);
        savedWallpaperIdentities_.remove(savedOutput);
        savedWallpapers_.insert(output, wallpaperId);
        const QString identity = stableOutputIdentity(output);
        if (!identity.isEmpty()) savedWallpaperIdentities_.insert(output, identity);
        QString stateError;
        if (!saveWallpaperState(savedWallpapers_, savedWallpaperIdentities_, &stateError))
          qWarning().noquote() << "could not update migrated wallpaper state:" << stateError;
      }

      qInfo().noquote()
          << "restored wallpaper" << wallpaperId << "on" << output;
    }

    if (pending > 0) {
      scheduleWallpaperRestoreRetry();
    }
  }

  void accept() {
    while (server_.hasPendingConnections()) {
      auto *socket = server_.nextPendingConnection();
      if (clients_.size() >= kMaxConnections) {
        socket->disconnectFromServer();
        socket->deleteLater();
        continue;
      }
      auto *client = new Client{socket, {}, false, 0};
      clients_ << client;
      connect(socket, &QLocalSocket::readyRead, this,
              [this, client] { readClient(client); });
      connect(socket, &QLocalSocket::bytesWritten, this, [client](qint64 bytes) {
        client->queued = std::max<qint64>(0, client->queued - bytes);
      });
      connect(socket, &QLocalSocket::disconnected, this, [this, client] {
        clients_.removeAll(client);
        client->socket->deleteLater();
        delete client;
      });
    }
  }

  void readClient(Client *client) {
    client->in += client->socket->readAll();
    if (client->in.size() > kMaxRequestInput && !client->in.contains('\n')) {
      client->socket->disconnectFromServer();
      return;
    }
    while (true) {
      const auto newline = client->in.indexOf('\n');
      if (newline < 0) break;
      const QByteArray line = client->in.left(newline);
      client->in.remove(0, newline + 1);
      if (line.size() > kMaxRequestInput) {
        client->socket->disconnectFromServer();
        return;
      }
      handle(client, line);
    }
  }

  void write(Client *client, const QJsonObject &object) {
    const QByteArray bytes =
        QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
    const qint64 pending = std::max(client->queued, client->socket->bytesToWrite());
    if (bytes.size() > kMaxResponse || pending + bytes.size() > kMaxPending) {
      client->socket->disconnectFromServer();
      return;
    }
    client->queued += bytes.size();
    client->socket->write(bytes);
  }

  void response(Client *client, const QJsonValue &id, const QJsonValue &result) {
    write(client, {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
  }

  void error(Client *client, const QJsonValue &id, int code, const QString &message) {
    write(client, {{"jsonrpc", "2.0"},
                   {"id", id},
                   {"error", QJsonObject{{"code", code}, {"message", message}}}});
  }

  void broadcast(const QString &method, const QJsonObject &params) {
    for (auto *client : clients_) {
      if (client->subscribed) {
        write(client, {{"jsonrpc", "2.0"}, {"method", method}, {"params", params}});
      }
    }
  }

  void steamInstallFinished(QProcess *process, const QString &workshopId,
                            const QPointer<QLocalSocket> &socket,
                            const QJsonValue &requestId, bool hadId, int exitCode) {
    const QString output = QString::fromUtf8(process->readAll());
    process->deleteLater();
    steamInstalls_.remove(workshopId);
    Client *target = nullptr;
    for (auto *candidate : clients_) {
      if (candidate->socket == socket) { target = candidate; break; }
    }
    const bool ok =
        output.contains(QStringLiteral("Success. Downloaded item"),
                        Qt::CaseInsensitive) ||
        (exitCode == 0 && output.contains(QStringLiteral("Success"), Qt::CaseInsensitive));
    if (!ok) {
      QString reason = QStringLiteral("steamcmd no completó la descarga");
      const auto lines = output.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
      for (const auto &line : lines) {
        if (line.contains(QStringLiteral("Failure"), Qt::CaseInsensitive) ||
            line.contains(QStringLiteral("ERROR"), Qt::CaseInsensitive)) {
          reason = line.trimmed().left(200);
          break;
        }
      }
      if (hadId && target) error(target, requestId, -32001, reason);
      return;
    }
    // Symlink de lo descargado en una carpeta custom del catálogo.
    const QString quark = QStringLiteral("/steamapps/workshop/content/431960/") + workshopId;
    const QString home = QDir::homePath();
    const QStringList roots{home + "/.steam/steamcmd", home + "/.steam/steam/steamcmd",
                            home + "/.local/share/Steam/steamcmd", home + "/Steam/steamcmd"};
    QString downloaded;
    for (const auto &root : roots) {
      const QString candidate = canonicalDir(root + quark);
      if (!candidate.isEmpty()) { downloaded = candidate; break; }
    }
    QString linked;
    const QString imports = sddmConfigDir() + "/steam-imports";
    if (!downloaded.isEmpty()) {
      QDir().mkpath(imports);
      linked = imports + "/" + workshopId;
      QFile::remove(linked);
      if (!QFile::link(downloaded, linked)) linked.clear();
    }
    if (!downloadsLinkedFolder(imports)) {
      Settings candidate = settings_;
      candidate.customFolders << imports;
      QString saveError;
      if (store_.save(candidate, &saveError)) {
        settings_ = candidate;
        settings_.corrupt = false;
      }
    }
    refreshAsync();
    if (hadId && target) {
      response(target, requestId, QJsonObject{{"id", workshopId}, {"installed", true},
                                              {"path", downloaded}, {"linked", linked}});
    }
  }

  bool downloadsLinkedFolder(const QString &imports) const {
    return settings_.customFolders.contains(imports);
  }

  QJsonObject catalogItem(const QString &id) const {
    for (const auto value : catalog_) {
      auto item = value.toObject();
      if (item.value("id").toString() == id) {
        item.insert(QStringLiteral("properties"),
                    WallpaperProperties::mergeOverrides(
                        item.value(QStringLiteral("properties")).toObject(),
                        propertyOverrides_.value(id)));
        return item;
      }
    }
    return {};
  }

  QJsonArray monitors() const {
    QJsonArray result;
    for (const auto value : listSessionOutputs()) {
      QJsonObject output = value.toObject();
      output.insert("currentWallpaperId",
                    renderers_->wallpaperId(output.value("name").toString()));
      result.append(output);
    }
    return result;
  }

  QJsonObject daemonStatus() const {
    const QJsonObject renderStatus = renderers_->status();
    return {{"phase", "F4 scene fallback + F3 SHM bridge"},
            {"catalog", QJsonObject{{"items", catalog_.size()},
                                     {"scanning", scanning_},
                                     {"generation", static_cast<qint64>(generation_)}}},
            {"watch", QJsonObject{{"backend", "inotify"},
                                   {"active", watcher_.active()},
                                   {"count", watcher_.watchCount()},
                                   {"failures", watcher_.failures()}}},
            {"renderers", renderStatus.value("outputs")},
            {"gaming", QJsonObject{{"mode", renderStatus.value("gamingMode")},
                                    {"active", renderStatus.value("gamingActive")}}},
            {"occlusion", QJsonObject{{"enabled", renderStatus.value("pauseOnCover")},
                                       {"coveredOutputs", renderStatus.value("coveredOutputs")}}},
            {"backend", QJsonObject{{"presentation", backend_.presentationName},
                                     {"compositor", backend_.compositorName},
                                     {"layerClientRunning", isLayerShellClientRunning()},
                                     {"hyprlandIpc", backend_.hasHyprlandIpc}}},
            {"watchdog", renderStatus.value("watchdog")},
            {"socket", QJsonObject{{"path", socketPath()},
                                    {"connections", clients_.size()}}}};
  }

  void handle(Client *client, const QByteArray &line) {
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError || document.isArray() ||
        !document.isObject()) {
      error(client, QJsonValue::Null, parseError.error == QJsonParseError::NoError
                                           ? -32600
                                           : -32700,
            parseError.error == QJsonParseError::NoError ? "invalid request"
                                                         : "parse error");
      return;
    }
    const QJsonObject request = document.object();
    const bool hasId = request.contains("id");
    const QJsonValue id = request.value("id");
    const bool validId = !hasId || id.isNull() || id.isString() || id.isDouble();
    if (request.value("jsonrpc") != "2.0" || !request.value("method").isString() ||
        !validId) {
      error(client, QJsonValue::Null, -32600, "invalid request");
      return;
    }
    const QString method = request.value("method").toString();
    const QJsonValue params = request.value("params");
    const auto reply = [&](const QJsonValue &result) {
      if (hasId) response(client, id, result);
    };
    const auto fail = [&](int code, const QString &message) {
      if (hasId) error(client, id, code, message);
    };
    const auto requireObject = [&] {
      if (!params.isUndefined() && !params.isObject()) {
        fail(-32602, "invalid params");
        return false;
      }
      return true;
    };

    if (method == "catalog.list") {
      if (!requireObject()) return;
      QJsonArray listed;
      for (const auto &value : catalog_) {
        auto item = value.toObject();
        const QString id = item.value("id").toString();
        item.insert(QStringLiteral("properties"),
                    WallpaperProperties::mergeOverrides(
                        item.value(QStringLiteral("properties")).toObject(),
                        propertyOverrides_.value(id)));
        listed.append(item);
      }
      reply(listed);
      return;
    }
    if (method == "catalog.refresh") {
      if (!requireObject()) return;
      refreshAsync();
      reply(QJsonObject{{"scheduled", true}, {"count", catalog_.size()},
                        {"generation", static_cast<qint64>(generation_)}});
      return;
    }
    if (method == "monitor.list") {
      if (!requireObject()) return;
      reply(monitors());
      return;
    }
    if (method == "events.subscribe") {
      if (!requireObject()) return;
      client->subscribed = true;
      reply(QJsonObject{{"subscribed", true}});
      return;
    }
    if (method == "settings.get") {
      if (!requireObject()) return;
      reply(asJson(settings_));
      return;
    }
    if (method == "status.get") {
      if (!requireObject()) return;
      reply(daemonStatus());
      return;
    }
    if (method == "catalog.addFolder") {
      if (!params.isObject() || !params.toObject().value("path").isString()) {
        fail(-32602, "invalid params");
        return;
      }
      const auto path = canonicalDir(params.toObject().value("path").toString());
      if (path.isEmpty()) {
        fail(-32602, "path must be an existing directory");
        return;
      }
      Settings candidate = settings_;
      const bool added = !candidate.customFolders.contains(path);
      if (added) candidate.customFolders << path;
      QString saveError;
      if (!store_.save(candidate, &saveError)) {
        fail(-32603, "settings write failed: " + saveError);
        return;
      }
      settings_ = candidate;
      settings_.corrupt = false;
      refreshAsync();
      reply(QJsonObject{{"path", path}, {"added", added}});
      return;
    }
    if (method == "settings.set") {
      if (!params.isObject()) {
        fail(-32602, "invalid params");
        return;
      }
      const auto patch = params.toObject();
      if (patch.isEmpty()) {
        fail(-32602, "empty patch");
        return;
      }
      for (auto it = patch.begin(); it != patch.end(); ++it) {
        if (it.key() != "favorites" && it.key() != "fpsCap" && it.key() != "defaultVolume" &&
            it.key() != "retryQuota" && it.key() != "wallpaper.scaleMode" &&
            it.key() != "wallpaper" && it.key() != "gamingMode" &&
            it.key() != "gamingBlacklist" && it.key() != "pauseOnCover") {
          fail(-32602, "unknown or immutable setting");
          return;
        }
      }
      if (patch.contains("wallpaper.scaleMode") && patch.contains("wallpaper")) {
        fail(-32602, "wallpaper scaleMode specified twice");
        return;
      }
      Settings next = settings_;
      if (patch.contains("favorites")) {
        const auto values = patch.value("favorites");
        if (!values.isArray()) {
          fail(-32602, "favorites must be an array of wallpaper ids");
          return;
        }
        QStringList favorites;
        for (const auto &value : values.toArray()) {
          if (!value.isString()) {
            fail(-32602, "favorites must be an array of wallpaper ids");
            return;
          }
          const auto favorite = value.toString().trimmed();
          if (favorite.isEmpty() || favorite.size() > 512) {
            fail(-32602, "favorites contains an invalid wallpaper id");
            return;
          }
          if (!favorites.contains(favorite)) favorites << favorite;
          if (favorites.size() > 10000) {
            fail(-32602, "favorites exceeds 10000 wallpaper ids");
            return;
          }
        }
        next.favorites = favorites;
      }
      if (patch.contains("fpsCap")) {
        if (!integerJson(patch.value("fpsCap"), 1, 240)) {
          fail(-32602, "fpsCap must be 1..240");
          return;
        }
        next.fpsCap = patch.value("fpsCap").toInt();
      }
      if (patch.contains("defaultVolume")) {
        const auto value = patch.value("defaultVolume");
        if (!value.isDouble() || value.toDouble() < 0 || value.toDouble() > 1) {
          fail(-32602, "defaultVolume must be 0..1");
          return;
        }
        next.defaultVolume = value.toDouble();
      }
      if (patch.contains("retryQuota")) {
        if (!integerJson(patch.value("retryQuota"), 0, 10)) {
          fail(-32602, "retryQuota must be 0..10");
          return;
        }
        next.retryQuota = patch.value("retryQuota").toInt();
      }
      if (patch.contains("gamingMode")) {
        const auto mode = patch.value("gamingMode");
        if (!mode.isString() || !validGamingMode(mode.toString())) {
          fail(-32602, "gamingMode must be auto, on or off");
          return;
        }
        next.gamingMode = mode.toString();
      }
      if (patch.contains("gamingBlacklist")) {
        QStringList patterns;
        if (!parseGamingBlacklist(patch.value("gamingBlacklist"), &patterns)) {
          fail(-32602, "gamingBlacklist must be an array of 2..128 char strings (max 64)");
          return;
        }
        next.gamingBlacklist = patterns;
      }
      if (patch.contains("pauseOnCover")) {
        if (!patch.value("pauseOnCover").isBool()) {
          fail(-32602, "pauseOnCover must be a boolean");
          return;
        }
        next.pauseOnCover = patch.value("pauseOnCover").toBool();
      }
      if (patch.contains("wallpaper.scaleMode") || patch.contains("wallpaper")) {
        QJsonValue mode;
        if (patch.contains("wallpaper.scaleMode")) {
          mode = patch.value("wallpaper.scaleMode");
        } else {
          const auto wallpaper=patch.value("wallpaper");
          if (!wallpaper.isObject() || wallpaper.toObject().size()!=1 ||
              !wallpaper.toObject().contains("scaleMode")) {
            fail(-32602, "wallpaper must contain only scaleMode");
            return;
          }
          mode=wallpaper.toObject().value("scaleMode");
        }
        if (!mode.isString() || !validScaleMode(mode.toString())) {
          fail(-32602, "wallpaper.scaleMode must be cover, fit or stretch");
          return;
        }
        next.wallpaperScaleMode=mode.toString();
      }
      QString saveError;
      if (!store_.save(next, &saveError)) {
        fail(-32603, "settings write failed: " + saveError);
        return;
      }
      const bool coverChanged = settings_.pauseOnCover != next.pauseOnCover;
      settings_ = next;
      settings_.corrupt = false;
      renderers_->setGamingMode(settings_.gamingMode);
      renderers_->setGamingBlacklist(settings_.gamingBlacklist);
      renderers_->setPauseOnCover(settings_.pauseOnCover);
      if (coverChanged) syncOcclusionWatcher();
      renderers_->setPlaybackOptions(qBound(1, settings_.fpsCap, 60),
                                     settings_.defaultVolume);
      reply(asJson(settings_));
      return;
    }
    if (method == "wallpaper.apply") {
      if (!params.isObject()) {
        fail(-32602, "invalid params");
        return;
      }
      const auto requestParams = params.toObject();
      const QString idValue = requestParams.value("id").toString();
      const QString output = requestParams.value("output").toString();
      if (idValue.isEmpty() || output.isEmpty()) {
        fail(-32602, "id and output are required");
        return;
      }
      if (!PlasmaWallpaperActivator::isCanonicalOutputRequest(output)) {
        fail(-32602, "output must not contain leading or trailing whitespace");
        return;
      }
      const QJsonObject item = catalogItem(idValue);
      if (item.isEmpty()) {
        fail(-32602, "unknown wallpaper id");
        return;
      }
      RendererOptions options{qBound(1, settings_.fpsCap, 60), settings_.defaultVolume,
                              settings_.wallpaperScaleMode};
      const QJsonArray sessionOutputs = listSessionOutputs();
      const QString connectedOutput = PlasmaWallpaperActivator::connectedOutputIdentity(
          output, sessionOutputs);
      const bool usePlasma = backend_.presentation == PresentationBackend::Plasma;
      PlasmaActivationPlan plasmaPlan;
      std::optional<PlasmaDbusTransport> plasmaTransport;
      std::optional<PlasmaWallpaperActivator> plasmaActivator;
      if (usePlasma && !connectedOutput.isEmpty()) {
        plasmaTransport.emplace();
        plasmaActivator.emplace(&*plasmaTransport);
        QString plasmaError;
        if (!plasmaActivator->preflight(connectedOutput, options.scaleMode,
                                        &plasmaPlan, &plasmaError)) {
          fail(-32003, QStringLiteral("Plasma activation mapping unavailable: %1").arg(plasmaError));
          return;
        }
        if (!PlasmaWallpaperActivator::mappingsMatchOutputs(
                plasmaPlan.mappingsBefore, sessionOutputs, &plasmaError)) {
          fail(-32003, QStringLiteral("Plasma activation mapping unavailable: %1").arg(plasmaError));
          return;
        }
      } else if (!usePlasma) {
        QString layerError;
        if (!ensureLayerShellClient(&layerError)) {
          fail(-32003, layerError);
          return;
        }
      }
      QString applyError;
      int applyCode = -32001;
      if (!renderers_->apply(item, output, options, &applyError, &applyCode)) {
        fail(applyCode, applyError);
        return;
      }
      if (plasmaActivator) {
        QString plasmaError;
        if (!plasmaActivator->commit(plasmaPlan, &plasmaError)) {
          renderers_->stop(connectedOutput);
          fail(-32003, QStringLiteral("Plasma activation failed after renderer apply: %1").arg(plasmaError));
          return;
        }
      }
      reply(QJsonObject{{"id", idValue}, {"output", output},
                        {"safeMode", renderers_->safeMode(output)}});
      return;
    }
    if (method == "wallpaper.setProperties") {
      if (!params.isObject()) {
        fail(-32602, "invalid params");
        return;
      }
      const auto requestParams = params.toObject();
      const QString idValue = requestParams.value("id").toString().trimmed();
      const QJsonValue valuesValue = requestParams.value("values");
      if (idValue.isEmpty() || idValue.size() > 512 || !valuesValue.isObject()) {
        fail(-32602, "id and values are required");
        return;
      }
      const QJsonObject item = catalogItem(idValue);
      if (item.isEmpty()) {
        fail(-32602, "unknown wallpaper id");
        return;
      }
      const QJsonObject schema = item.value("properties").toObject();
      const QJsonObject incoming = valuesValue.toObject();
      if (incoming.isEmpty() || incoming.size() > 512) {
        fail(-32602, "values must be a non-empty object");
        return;
      }
      QJsonObject merged = propertyOverrides_.value(idValue);
      for (auto it = incoming.begin(); it != incoming.end(); ++it) {
        const QString key = it.key().trimmed();
        if (key.isEmpty() || key.size() > 128 || !schema.contains(key)) continue;
        if (!(it.value().isBool() || it.value().isDouble() || it.value().isString() ||
              it.value().isNull())) {
          fail(-32602, "property values must be bool, number or string");
          return;
        }
        if (it.value().isString() && it.value().toString().size() > 4096) {
          fail(-32602, "property string is too long");
          return;
        }
        merged.insert(key, it.value());
      }
      propertyOverrides_.insert(idValue, merged);
      QString saveError;
      if (!saveWallpaperProperties(propertyOverrides_, &saveError)) {
        fail(-32603, "wallpaper properties write failed: " + saveError);
        return;
      }
      RendererOptions options{qBound(1, settings_.fpsCap, 60), settings_.defaultVolume,
                              settings_.wallpaperScaleMode};
      QJsonArray applied;
      const QJsonObject renderStatus = renderers_->status();
      for (const auto &row : renderStatus.value("outputs").toArray()) {
        const auto outputRow = row.toObject();
        if (outputRow.value("wallpaperId").toString() != idValue) continue;
        const QString output = outputRow.value("output").toString();
        if (output.isEmpty()) continue;
        QString applyError;
        int applyCode = -32001;
        if (renderers_->apply(catalogItem(idValue), output, options, &applyError, &applyCode)) {
          applied.append(output);
        } else {
          qWarning().noquote() << "property re-apply failed" << output << applyError;
        }
      }
      reply(QJsonObject{{"id", idValue}, {"applied", applied}});
      return;
    }
    if (method == "wallpaper.stop") {
      if (!params.isObject() || !params.toObject().value("output").isString() ||
          params.toObject().value("output").toString().trimmed().isEmpty()) {
        fail(-32602, "output is required");
        return;
      }
      reply(renderers_->stop(params.toObject().value("output").toString()));
      return;
    }
    if (method == "preview.frame") {
      if (!params.isObject() || !params.toObject().value("output").isString() ||
          params.toObject().value("output").toString().trimmed().isEmpty()) {
        fail(-32602, "output is required");
        return;
      }
      const auto object = params.toObject();
      const QString output = object.value("output").toString();
      const auto boundedDimension = [&object, &fail](const char *key) -> int {
        if (!object.contains(QLatin1String(key))) return 0;
        const QJsonValue value = object.value(QLatin1String(key));
        if (!integerJson(value, 64, 3840)) {
          fail(-32602, QStringLiteral("%1 must be an integer between 64 and 3840").arg(key));
          return -1;
        }
        return value.toInt();
      };
      const int maxWidth = boundedDimension("maxWidth");
      if (maxWidth < 0) return;
      const int maxHeight = boundedDimension("maxHeight");
      if (maxHeight < 0) return;
      QImage frame = renderers_->lastFrame(output);
      if (frame.isNull()) {
        fail(-32001, "renderer unavailable");
        return;
      }
      if (maxWidth > 0 || maxHeight > 0) {
        const int width = maxWidth > 0 ? maxWidth : frame.width();
        const int height = maxHeight > 0 ? maxHeight : frame.height();
        if (frame.width() > width || frame.height() > height) {
          frame = frame.scaled(width, height, Qt::KeepAspectRatio,
                               Qt::SmoothTransformation);
        }
      }
      QByteArray jpeg;
      QBuffer buffer(&jpeg);
      if (!buffer.open(QIODevice::WriteOnly) || !frame.save(&buffer, "JPEG", 85)) {
        fail(-32001, "renderer unavailable");
        return;
      }
      reply(QJsonObject{{"mimeType", "image/jpeg"},
                        {"data", QString::fromLatin1(jpeg.toBase64())},
                        {"width", frame.width()},
                        {"height", frame.height()},
                        {"safeMode", renderers_->safeMode(output)}});
      return;
    }
    if (method == "sddm.snapshot") {
      if (!requireObject()) return;
      const auto manager = detectDisplayManager();
      const auto managerError = [&manager](const QString &detail) {
        return QStringLiteral("%1: %2").arg(displayManagerLabel(manager.kind), detail);
      };
      const auto object = params.isObject() ? params.toObject() : QJsonObject{};
      const QJsonValue requireActiveValue = object.value("requireActive");
      // This is deliberately an opt-in, one-way flag: older callers that omit
      // it retain the historical fallback behaviour, while callers that opt
      // in cannot silently turn the guard back off with `false`.
      if (!requireActiveValue.isUndefined() &&
          (!requireActiveValue.isBool() || !requireActiveValue.toBool())) {
        fail(-32602, managerError("requireActive debe ser true cuando se incluye"));
        return;
      }
      const bool requireActive = requireActiveValue.isBool();
      QDir().mkpath(sddmConfigDir());
      QString dest = sddmConfigDir() + "/sddm-background.png";
      if (object.value("destPath").isString() &&
          !object.value("destPath").toString().trimmed().isEmpty()) {
        const QString requested = QDir::cleanPath(object.value("destPath").toString().trimmed());
        const QString root = canonicalDir(sddmConfigDir());
        if (requested.isEmpty() || !QDir::isAbsolutePath(requested) ||
            !requested.endsWith(QStringLiteral(".png"), Qt::CaseInsensitive) ||
            root.isEmpty() || !isWithin(root, requested)) {
          fail(-32602, managerError("destPath debe ser un .png dentro de ~/.config/anispaper"));
          return;
        }
        dest = requested;
      }
      const QString requestedOutput = object.value("output").toString().trimmed();
      QImage frame;
      QString usedOutput = requestedOutput;
      if (requireActive) {
        if (requestedOutput.isEmpty()) {
          fail(-32602, managerError("output es obligatorio cuando requireActive es true"));
          return;
        }
        frame = renderers_->lastFrame(requestedOutput);
        if (frame.isNull()) {
          fail(-32001, managerError(
              QStringLiteral("no hay renderer/frame activo para el output solicitado (%1); no se usó fallback")
                  .arg(requestedOutput)));
          return;
        }
      } else if (!requestedOutput.isEmpty()) {
        frame = renderers_->lastFrame(requestedOutput);
      }
      if (!requireActive && frame.isNull()) {
        for (const auto &monitor : listSessionOutputs()) {
          const QString name = monitor.toObject().value("name").toString();
          frame = renderers_->lastFrame(name);
          if (!frame.isNull()) { usedOutput = name; break; }
        }
      }
      // Legacy callers without requireActive still receive the historical
      // fallback image. Strict callers returned above instead.
      if (!requireActive && frame.isNull()) {
        frame = StaticImageRenderer::defaultFrame(1920, 1080);
        usedOutput.clear();
      }
      QSaveFile file(dest);
      if (!file.open(QIODevice::WriteOnly) || !frame.save(&file, "PNG") ||
          !file.commit()) {
        fail(-32603, managerError("no se pudo escribir el PNG de SDDM"));
        return;
      }
      reply(QJsonObject{{"path", dest}, {"width", frame.width()},
                        {"height", frame.height()}, {"output", usedOutput},
                        {"manager", displayManagerId(manager.kind)},
                        {"managerLabel", displayManagerLabel(manager.kind)},
                        {"managerUnit", manager.unit},
                        {"scope", "display-manager-greeter"},
                        {"lockScreenChanged", false}});
      return;
    }
    if (method == "sddm.installTheme") {
      if (!requireObject()) return;
      const auto manager = detectDisplayManager();
      if (manager.kind == DisplayManagerKind::Unknown) {
        fail(-32004,
             QStringLiteral("display manager=unknown: no supported display manager was detected; "
                            "refusing SDDM installation and making no changes"));
        return;
      }
      const auto managerError = [&manager](const QString &detail) {
        return QStringLiteral("%1: %2").arg(displayManagerLabel(manager.kind), detail);
      };
      const QString png = sddmConfigDir() + "/sddm-background.png";
      if (!QFileInfo(png).isFile()) {
        fail(-32001, managerError("no hay captura: ejecutá sddm.snapshot primero"));
        return;
      }
      if (manager.kind == DisplayManagerKind::PlasmaLogin) {
        // KAuth is asynchronous: while the greeter asks for credentials,
        // status/preview and the renderers must remain responsive.
        const QPointer<QLocalSocket> socketGuard(client->socket);
        const QJsonValue requestId = id;
        const bool requestHasId = hasId;
        const QString managerId = displayManagerId(manager.kind);
        const QString managerLabel = displayManagerLabel(manager.kind);
        const QString managerUnit = manager.unit;
        installPlasmaLoginWallpaperAsync(
            png, this,
            [this, socketGuard, requestId, requestHasId, managerId, managerLabel,
             managerUnit](bool installed, const QString &plasmaError) {
              if (!socketGuard || !requestHasId) return;
              Client *target = nullptr;
              for (auto *candidate : clients_) {
                if (candidate->socket == socketGuard.data()) {
                  target = candidate;
                  break;
                }
              }
              if (!target) return;
              if (!installed) {
                error(target, requestId, -32004, plasmaError);
                return;
              }
              response(target, requestId,
                       QJsonObject{{"theme", "org.kde.image"},
                                   {"installed", true},
                                   {"manager", managerId},
                                   {"managerLabel", managerLabel},
                                   {"managerUnit", managerUnit},
                                   {"route", "org.kde.kcontrol.kcmplasmalogin.save"},
                                   {"scope", "display-manager-greeter"},
                                   {"lockScreenChanged", false}});
            });
        return;
      }
      const QString stage = sddmConfigDir() + "/sddm-theme/anis-star";
      QDir(stage).removeRecursively();
      const QString base = activeSddmThemeDir();
      if (base.isEmpty() || !copyRecursive(base, stage)) {
        fail(-32001, managerError("no se encontró un tema base de SDDM copiable"));
        return;
      }
      if (!QFile::copy(png, stage + "/background.png")) {
        fail(-32603, managerError("no se pudo copiar el fondo al tema staged"));
        return;
      }
      // Mantener el Main.qml del tema base; solo reemplazar el fondo.
      const QString confPath = stage + "/theme.conf";
      QString conf;
      {
        QFile in(confPath);
        if (in.open(QIODevice::ReadOnly | QIODevice::Text)) {
          conf = QString::fromUtf8(in.readAll());
        }
      }
      const QRegularExpression bg(QStringLiteral("(?m)^background=.*$"));
      if (bg.match(conf).hasMatch()) {
        conf.replace(bg, QStringLiteral("background=background.png"));
      } else if (conf.contains(QStringLiteral("[General]"))) {
        conf.replace(QStringLiteral("[General]"),
                     QStringLiteral("[General]\ntype=image\nbackground=background.png"));
      } else {
        conf = QStringLiteral("[General]\ntype=image\ncolor=#0A0D14\nbackground=background.png\n");
      }
      {
        QSaveFile out(confPath);
        if (!out.open(QIODevice::WriteOnly) || out.write(conf.toUtf8()) < 0 ||
            !out.commit()) {
          fail(-32603, managerError("no se pudo escribir theme.conf del tema staged"));
          return;
        }
      }
      const QString helper = resolveSddmHelper();
      if (helper.isEmpty()) {
        fail(-32001, managerError("helper anispaper-sddm-install no encontrado o sin permiso de ejecución"));
        return;
      }
      QProcess process;
      process.start(QStringLiteral("pkexec"), {helper, stage});
      if (!process.waitForStarted(15000)) {
        fail(-32001, managerError("pkexec no arrancó"));
        return;
      }
      if (!process.waitForFinished(180000) ||
          process.exitStatus() != QProcess::NormalExit ||
          process.exitCode() != 0) {
        fail(-32001, managerError("pkexec fue cancelado o falló (" +
                          QString::number(process.exitCode()) + ")"));
        return;
      }
      reply(QJsonObject{{"theme", "anis-star"},
                        {"installed", true}, {"staged", stage},
                        {"manager", displayManagerId(manager.kind)},
                        {"managerLabel", displayManagerLabel(manager.kind)},
                        {"managerUnit", manager.unit},
                        {"scope", "display-manager-greeter"},
                        {"lockScreenChanged", false}});
      return;
    }
    if (method == "steam.install") {
      if (!params.isObject() || !params.toObject().value("id").isString()) {
        fail(-32602, "invalid params");
        return;
      }
      QString workshopId = params.toObject().value("id").toString().trimmed();
      if (workshopId.startsWith(QStringLiteral("steam:"))) workshopId = workshopId.mid(6);
      static const QRegularExpression idRx(QStringLiteral("^\\d{1,20}$"));
      if (!idRx.match(workshopId).hasMatch()) {
        fail(-32602, "id debe ser numérico");
        return;
      }
      const auto envCmd = qEnvironmentVariable("ANISPAPER_STEAMCMD");
      QString steamcmd = !envCmd.isEmpty()
          ? envCmd
          : QStandardPaths::findExecutable(QStringLiteral("steamcmd"));
      if (steamcmd.isEmpty()) {
        const QString home = QDir::homePath();
        const QStringList candidates{
            home + "/.local/share/anispaper/steamcmd/steamcmd.sh",
            home + "/.steam/steamcmd/steamcmd.sh",
            home + "/.local/share/Steam/steamcmd/steamcmd.sh"};
        for (const auto &candidate : candidates) {
          if (QFileInfo::exists(candidate) && QFileInfo(candidate).isExecutable()) {
            steamcmd = candidate;
            break;
          }
        }
      }
      if (steamcmd.isEmpty()) {
        fail(-32001, "steamcmd no está instalado (yay -S steamcmd)");
        return;
      }
      if (steamInstalls_.contains(workshopId)) {
        fail(-32000, "ya hay una descarga en curso para ese id");
        return;
      }
      auto *process = new QProcess(this);
      steamInstalls_.insert(workshopId, process);
      QPointer<QLocalSocket> socketGuard = client->socket;
      const QJsonValue requestId = id;
      const bool hadId = hasId;
      auto *daemonThis = this;
      QObject::connect(process, &QProcess::finished, this,
                       [daemonThis, process, workshopId, socketGuard, requestId,
                        hadId](int exitCode, QProcess::ExitStatus) {
                         daemonThis->steamInstallFinished(process, workshopId, socketGuard,
                                                          requestId, hadId, exitCode);
                       });
      process->start(steamcmd, {QStringLiteral("+login"), QStringLiteral("anonymous"),
                                QStringLiteral("+workshop_download_item"),
                                QStringLiteral("431960"), workshopId,
                                QStringLiteral("+quit")});
      if (!process->waitForStarted(10000)) {
        steamInstalls_.remove(workshopId);
        process->deleteLater();
        fail(-32001, "steamcmd no arrancó");
        return;
      }
      return;  // la respuesta llega cuando steamcmd termina (async)
    }
    fail(-32601, "method not found");
  }

  void cleanSocket() {
    if (inode_ == 0) return;
    struct stat current {};
    const auto path = socketPath().toUtf8();
    if (lstat(path.constData(), &current) == 0 && current.st_dev == inodeDev_ &&
        current.st_ino == inode_) {
      ::unlink(path.constData());
    }
  }

  SettingsStore store_;
  Settings settings_;
  QHash<QString, QString> savedWallpapers_;
  QHash<QString, QString> savedWallpaperIdentities_;
  QHash<QString, QJsonObject> propertyOverrides_;
  QJsonArray catalog_;
  QLocalServer server_;
  QList<Client *> clients_;
  Watcher watcher_;
  QThreadPool pool_;
  RendererManager *renderers_ = nullptr;
  DesktopBackendInfo backend_;
  GamingDbusAdaptor *gamingAdaptor_ = nullptr;
  QDBusServiceWatcher *kwinWatcher_ = nullptr;
  HyprlandOcclusionWatcher *hyprlandWatcher_ = nullptr;
  QProcess *layerClient_ = nullptr;
  bool shuttingDown_ = false;
  bool gamingBusOwned_ = false;
  QHash<QString, QProcess *> steamInstalls_;
  bool scanning_ = false;
  bool queuedRefresh_ = false;
  bool restoreScheduled_ = false;
  int restoreAttempt_ = 0;
  quint64 generation_ = 0;
  dev_t inodeDev_{};
  ino_t inode_{};
};
}
int main(int argc, char **argv) {
  if (isRendererChildInvocation(argc, argv)) {
    return runRendererChild(argc, argv);
  }
  ::mallopt(M_ARENA_MAX, 2);
  ::mallopt(M_MMAP_THRESHOLD, 128 * 1024);
  ::mallopt(M_TRIM_THRESHOLD, 256 * 1024);

  int shutdownPipe[2] = {-1, -1};
  if (::pipe2(shutdownPipe, O_CLOEXEC | O_NONBLOCK) != 0) {
    fprintf(stderr, "anis-paperd: cannot create shutdown pipe: %s\n",
            std::strerror(errno));
    return 1;
  }
  struct sigaction shutdownAction {};
  shutdownAction.sa_sigaction = daemonSignalHandler;
  shutdownAction.sa_flags = SA_SIGINFO;
  sigemptyset(&shutdownAction.sa_mask);
  sigaction(SIGTERM, &shutdownAction, nullptr);
  sigaction(SIGINT, &shutdownAction, nullptr);
  g_shutdownPipeWrite = shutdownPipe[1];

  QCoreApplication app(argc, argv);
  removeStaleSceneTransports();
  QSocketNotifier shutdownNotifier(shutdownPipe[0], QSocketNotifier::Read);
  QObject::connect(&shutdownNotifier, &QSocketNotifier::activated,
                   &app, [&app, readFd = shutdownPipe[0]](qintptr) {
                     char bytes[64];
                     while (::read(readFd, bytes, sizeof(bytes)) > 0) {
                     }
                     app.quit();
                   });
  Daemon daemon;
  QString error;
  if (!daemon.start(&error)) {
    fprintf(stderr, "anis-paperd: %s\n", error.toUtf8().constData());
    g_shutdownPipeWrite = -1;
    ::close(shutdownPipe[0]);
    ::close(shutdownPipe[1]);
    return 1;
  }
  const int result = app.exec();
  g_shutdownPipeWrite = -1;
  ::close(shutdownPipe[0]);
  ::close(shutdownPipe[1]);
  return result;
}

// GamingDbusAdaptor's Q_OBJECT lives in this translation unit (the daemon is a
// single .cpp), so its moc output is included here.
#include "main.moc"
