#include <wayland-client.h>

#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr uint32_t kAnchorAll = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
constexpr uint32_t kMinFrameDim = 64;
constexpr uint32_t kMaxFrameWidth = 7680;
constexpr uint32_t kMaxFrameHeight = 4320;
constexpr size_t kMaxShmBytes = 256U * 1024U * 1024U;

// Matches src/bridge/frame_protocol.h exact 32-byte wire ABI.
struct __attribute__((packed)) BridgeHeader {
  char magic[4];
  uint32_t width;
  uint32_t height;
  uint64_t frameNo;
  uint64_t timestampNs;
  uint32_t stride;
};

static_assert(sizeof(BridgeHeader) == 32,
              "BridgeHeader must remain 32 bytes to match FrameHeader");

uint64_t loadBridgeFrameNo(const BridgeHeader *hdr) {
  if (!hdr) return 0;
  uint64_t value = 0;
  __atomic_load(&hdr->frameNo, &value, __ATOMIC_ACQUIRE);
  return value;
}

int g_signalPipeWrite = -1;

void handleSignal(int) {
  if (g_signalPipeWrite >= 0) {
    const char byte = 1;
    const ssize_t ignored = ::write(g_signalPipeWrite, &byte, 1);
    (void)ignored;
  }
}

std::string sanitizeOutputName(std::string_view input) {
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
    input.remove_prefix(1);
  }
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
    input.remove_suffix(1);
  }
  std::string result;
  result.reserve(input.size());
  for (const unsigned char ch : input) {
    if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.') {
      result.push_back(static_cast<char>(ch));
    } else {
      result.push_back('_');
    }
  }
  return result.empty() ? std::string("unknown") : result;
}

int createAnonShmFd(size_t bytes) {
  int fd = -1;
#ifdef __linux__
  fd = ::memfd_create("anispaper-layer", MFD_CLOEXEC);
#endif
  if (fd < 0) {
    const char *runtime = std::getenv("XDG_RUNTIME_DIR");
    std::string tmpl = std::string(runtime && *runtime ? runtime : "/tmp") +
                       "/anispaper-layer-XXXXXX";
    std::vector<char> path(tmpl.begin(), tmpl.end());
    path.push_back('\0');
    fd = ::mkstemp(path.data());
    if (fd >= 0) {
      ::unlink(path.data());
      ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
  }
  if (fd < 0) return -1;
  if (::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// Converts tightly packed RGBA8888 rows to little-endian XRGB8888 (B, G, R, 0xFF).
void copyRgbaToXrgb(uint8_t *dst, const uint8_t *src, uint32_t width,
                    uint32_t height, uint32_t srcStride) {
  for (uint32_t y = 0; y < height; ++y) {
    const uint32_t *s = reinterpret_cast<const uint32_t *>(src + static_cast<size_t>(y) * srcStride);
    uint32_t *d = reinterpret_cast<uint32_t *>(dst + static_cast<size_t>(y) * width * 4U);
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t px = s[x];
      // Little-endian RGBA: bits 0..7=R, 8..15=G, 16..23=B, 24..31=A
      // Little-endian XRGB/ARGB: bits 0..7=B, 8..15=G, 16..23=R, 24..31=0xFF
      d[x] = 0xFF000000U |
             ((px & 0x000000FFU) << 16) |
             (px & 0x0000FF00U) |
             ((px & 0x00FF0000U) >> 16);
    }
  }
}

void copyRgbaDirect(uint8_t *dst, const uint8_t *src, uint32_t width,
                    uint32_t height, uint32_t srcStride) {
  const size_t dstRow = static_cast<size_t>(width) * 4U;
  if (srcStride == dstRow) {
    std::memcpy(dst, src, dstRow * height);
    return;
  }
  for (uint32_t y = 0; y < height; ++y) {
    std::memcpy(dst + static_cast<size_t>(y) * dstRow,
                src + static_cast<size_t>(y) * srcStride, dstRow);
  }
}

struct BridgeMapping {
  std::string shmName;
  std::string fsPath;
  int fd{-1};
  void *data{MAP_FAILED};
  size_t bytes{};
  dev_t dev{};
  ino_t ino{};

  ~BridgeMapping() { close(); }

  void close() {
    if (data != MAP_FAILED) {
      ::munmap(data, bytes);
      data = MAP_FAILED;
    }
    bytes = 0;
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
    dev = 0;
    ino = 0;
  }

  bool isOpen() const {
    return fd >= 0 && data != MAP_FAILED && bytes >= sizeof(BridgeHeader);
  }

  const BridgeHeader *header() const {
    return isOpen() ? static_cast<const BridgeHeader *>(data) : nullptr;
  }

  bool syncOpen(const std::string &name) {
    if (shmName != name) {
      close();
      shmName = name;
      fsPath = std::string("/dev/shm") + shmName;
    }
    struct stat st {};
    if (::stat(fsPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        static_cast<size_t>(st.st_size) < sizeof(BridgeHeader) ||
        static_cast<size_t>(st.st_size) > kMaxShmBytes) {
      if (isOpen()) close();
      return false;
    }
    if (isOpen() && st.st_dev == dev && st.st_ino == ino &&
        static_cast<size_t>(st.st_size) == bytes) {
      return true;
    }
    close();
    const int newFd = ::shm_open(shmName.c_str(), O_RDONLY | O_CLOEXEC, 0);
    if (newFd < 0) return false;
    struct stat fst {};
    if (::fstat(newFd, &fst) != 0 ||
        static_cast<size_t>(fst.st_size) < sizeof(BridgeHeader) ||
        static_cast<size_t>(fst.st_size) > kMaxShmBytes) {
      ::close(newFd);
      return false;
    }
    const size_t size = static_cast<size_t>(fst.st_size);
    void *mapped = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, newFd, 0);
    if (mapped == MAP_FAILED) {
      ::close(newFd);
      return false;
    }
    fd = newFd;
    data = mapped;
    bytes = size;
    dev = fst.st_dev;
    ino = fst.st_ino;
    return true;
  }
};

struct ShmSlot {
  int fd{-1};
  void *data{MAP_FAILED};
  size_t bytes{};
  uint32_t width{};
  uint32_t height{};
  uint32_t format{};
  wl_shm_pool *pool{};
  wl_buffer *buffer{};
  bool busy{false};
  bool retireOnRelease{false};

  ~ShmSlot() {
    if (buffer) wl_buffer_destroy(buffer);
    if (pool) wl_shm_pool_destroy(pool);
    if (data != MAP_FAILED) ::munmap(data, bytes);
    if (fd >= 0) ::close(fd);
  }
};

struct App;

struct OutputSurface {
  App *app{};
  uint32_t globalName{};
  uint32_t outputVersion{1};
  wl_output *output{};
  std::string name;
  int32_t scale{1};
  bool doneReceived{false};

  wl_surface *surface{};
  zwlr_layer_surface_v1 *layerSurface{};
  wp_viewport *viewport{};
  wl_callback *frameCallback{};
  bool configured{false};
  bool closed{false};
  bool framePending{false};
  bool forcePresent{false};
  bool surfaceHasBuffer{false};
  uint32_t configuredWidth{};
  uint32_t configuredHeight{};

  BridgeMapping bridge;
  uint64_t lastPresentedFrameNo{0};
  dev_t lastPresentedDev{0};
  ino_t lastPresentedIno{0};
  std::chrono::steady_clock::time_point lastStatCheck{};
  std::chrono::steady_clock::time_point lastFramePresentedAt{};

  std::array<std::unique_ptr<ShmSlot>, 2> slots;
  std::vector<std::unique_ptr<ShmSlot>> retiredSlots;

  ~OutputSurface() { destroyWaylandObjects(); }

  void destroyWaylandObjects() {
    if (frameCallback) {
      wl_callback_destroy(frameCallback);
      frameCallback = nullptr;
    }
    framePending = false;
    slots[0].reset();
    slots[1].reset();
    retiredSlots.clear();
    if (viewport) {
      wp_viewport_destroy(viewport);
      viewport = nullptr;
    }
    if (layerSurface) {
      zwlr_layer_surface_v1_destroy(layerSurface);
      layerSurface = nullptr;
    }
    if (surface) {
      wl_surface_destroy(surface);
      surface = nullptr;
    }
    if (output) {
      wl_output_destroy(output);
      output = nullptr;
    }
  }
};

struct App {
  wl_display *display{};
  wl_registry *registry{};
  wl_compositor *compositor{};
  uint32_t compositorVersion{1};
  wl_shm *shm{};
  zwlr_layer_shell_v1 *layerShell{};
  uint32_t layerShellVersion{1};
  wp_viewporter *viewporter{};

  bool hasXbgr8888{false};
  bool hasAbgr8888{false};
  bool hasXrgb8888{false};
  bool hasArgb8888{false};
  bool forceXrgb{false};
  bool verbose{false};
  std::string filterOutput;
  std::string shmPrefix{"/anispaper-"};

  std::vector<std::unique_ptr<OutputSurface>> outputs;
  bool running{true};

  uint32_t preferredShmFormat(bool *needsSwizzle) const {
    if (!forceXrgb) {
      if (hasXbgr8888) {
        *needsSwizzle = false;
        return WL_SHM_FORMAT_XBGR8888;
      }
      if (hasAbgr8888) {
        *needsSwizzle = false;
        return WL_SHM_FORMAT_ABGR8888;
      }
    }
    *needsSwizzle = true;
    if (hasXrgb8888) return WL_SHM_FORMAT_XRGB8888;
    return WL_SHM_FORMAT_ARGB8888;
  }

  void log(std::string_view msg) const {
    if (!verbose) return;
    std::cerr << "anis-paper-layer: " << msg << '\n' << std::flush;
  }
};

void bufferRelease(void *data, wl_buffer *) {
  auto *slot = static_cast<ShmSlot *>(data);
  slot->busy = false;
}

constexpr wl_buffer_listener kBufferListener = {bufferRelease};

std::unique_ptr<ShmSlot> allocateSlot(App &app, uint32_t width, uint32_t height,
                                      uint32_t format) {
  const uint64_t bytes64 = static_cast<uint64_t>(width) * height * 4ULL;
  if (bytes64 == 0 || bytes64 > kMaxShmBytes) return nullptr;
  const size_t bytes = static_cast<size_t>(bytes64);
  const int fd = createAnonShmFd(bytes);
  if (fd < 0) return nullptr;
  void *mapped = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mapped == MAP_FAILED) {
    ::close(fd);
    return nullptr;
  }
  auto slot = std::make_unique<ShmSlot>();
  slot->fd = fd;
  slot->data = mapped;
  slot->bytes = bytes;
  slot->width = width;
  slot->height = height;
  slot->format = format;
  slot->pool = wl_shm_create_pool(app.shm, fd, static_cast<int32_t>(bytes));
  if (!slot->pool) return nullptr;
  slot->buffer = wl_shm_pool_create_buffer(slot->pool, 0, static_cast<int32_t>(width),
                                           static_cast<int32_t>(height),
                                           static_cast<int32_t>(width * 4U), format);
  if (!slot->buffer) return nullptr;
  wl_buffer_add_listener(slot->buffer, &kBufferListener, slot.get());
  return slot;
}

void frameDone(void *data, wl_callback *callback, uint32_t) {
  auto *out = static_cast<OutputSurface *>(data);
  if (out->frameCallback == callback) {
    out->frameCallback = nullptr;
  }
  wl_callback_destroy(callback);
  out->framePending = false;
}

constexpr wl_callback_listener kFrameListener = {frameDone};

void updateOpaqueRegion(OutputSurface &out) {
  if (!out.surface || !out.app || !out.app->compositor ||
      out.configuredWidth == 0 || out.configuredHeight == 0) {
    return;
  }
  wl_region *opaque = wl_compositor_create_region(out.app->compositor);
  if (!opaque) return;
  wl_region_add(opaque, 0, 0, static_cast<int32_t>(out.configuredWidth),
                static_cast<int32_t>(out.configuredHeight));
  wl_surface_set_opaque_region(out.surface, opaque);
  wl_region_destroy(opaque);
}

void layerConfigure(void *data, zwlr_layer_surface_v1 *layerSurface, uint32_t serial,
                    uint32_t width, uint32_t height) {
  auto *out = static_cast<OutputSurface *>(data);
  zwlr_layer_surface_v1_ack_configure(layerSurface, serial);
  if (width > 0 && height > 0) {
    out->configuredWidth = width;
    out->configuredHeight = height;
    updateOpaqueRegion(*out);
  }
  out->configured = true;
  out->forcePresent = true;
  if (out->app) {
    out->app->log("configured output=" + out->name + " size=" +
                  std::to_string(out->configuredWidth) + "x" +
                  std::to_string(out->configuredHeight));
  }
}

void layerClosed(void *data, zwlr_layer_surface_v1 *) {
  auto *out = static_cast<OutputSurface *>(data);
  out->closed = true;
  if (out->app) {
    out->app->log("layer surface closed by compositor for output=" + out->name);
  }
}

constexpr zwlr_layer_surface_v1_listener kLayerListener = {layerConfigure, layerClosed};

void ensureLayerSurface(OutputSurface &out) {
  if (!out.app || !out.app->compositor || !out.app->layerShell || out.layerSurface) {
    return;
  }
  if (!out.app->filterOutput.empty() && out.name != out.app->filterOutput) {
    return;
  }
  out.surface = wl_compositor_create_surface(out.app->compositor);
  if (!out.surface) return;

  // Wallpapers never capture pointer or touch input.
  if (wl_region *emptyInput = wl_compositor_create_region(out.app->compositor)) {
    wl_surface_set_input_region(out.surface, emptyInput);
    wl_region_destroy(emptyInput);
  }

  out.layerSurface = zwlr_layer_shell_v1_get_layer_surface(
      out.app->layerShell, out.surface, out.output,
      ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "anispaper");
  if (!out.layerSurface) {
    wl_surface_destroy(out.surface);
    out.surface = nullptr;
    return;
  }
  zwlr_layer_surface_v1_add_listener(out.layerSurface, &kLayerListener, &out);
  zwlr_layer_surface_v1_set_anchor(out.layerSurface, kAnchorAll);
  zwlr_layer_surface_v1_set_size(out.layerSurface, 0, 0);
  // -1 instructs wlr-layer-shell compositors (Hyprland, Sway, Labwc, Niri)
  // to ignore exclusive zones of bars like Waybar so the wallpaper fills the
  // entire output behind panels.
  zwlr_layer_surface_v1_set_exclusive_zone(out.layerSurface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      out.layerSurface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);

  if (out.app->viewporter) {
    out.viewport = wp_viewporter_get_viewport(out.app->viewporter, out.surface);
  }

  wl_surface_commit(out.surface);
  out.app->log("created background layer surface for output=" + out.name);
}

void outputGeometry(void *, wl_output *, int32_t, int32_t, int32_t, int32_t,
                    int32_t, const char *, const char *, int32_t) {}

void outputMode(void *, wl_output *, uint32_t, int32_t, int32_t, int32_t) {}

void outputScale(void *data, wl_output *, int32_t factor) {
  auto *out = static_cast<OutputSurface *>(data);
  const int32_t nextScale = std::max<int32_t>(1, factor);
  if (out->scale != nextScale) {
    out->scale = nextScale;
    out->forcePresent = true;
  }
}

void outputName(void *data, wl_output *, const char *name) {
  auto *out = static_cast<OutputSurface *>(data);
  if (name && *name) {
    out->name = name;
  }
}

void outputDescription(void *, wl_output *, const char *) {}

void outputDone(void *data, wl_output *) {
  auto *out = static_cast<OutputSurface *>(data);
  out->doneReceived = true;
  if (out->name.empty()) {
    out->name = "output-" + std::to_string(out->globalName);
  }
  ensureLayerSurface(*out);
}

constexpr wl_output_listener kOutputListener = {
    outputGeometry, outputMode, outputDone, outputScale, outputName, outputDescription};

void shmFormat(void *data, wl_shm *, uint32_t format) {
  auto *app = static_cast<App *>(data);
  switch (format) {
    case WL_SHM_FORMAT_XBGR8888:
      app->hasXbgr8888 = true;
      break;
    case WL_SHM_FORMAT_ABGR8888:
      app->hasAbgr8888 = true;
      break;
    case WL_SHM_FORMAT_XRGB8888:
      app->hasXrgb8888 = true;
      break;
    case WL_SHM_FORMAT_ARGB8888:
      app->hasArgb8888 = true;
      break;
    default:
      break;
  }
}

constexpr wl_shm_listener kShmListener = {shmFormat};

void registryGlobal(void *data, wl_registry *registry, uint32_t name,
                    const char *interface, uint32_t version) {
  auto *app = static_cast<App *>(data);
  const std::string_view iface(interface ? interface : "");
  if (iface == wl_compositor_interface.name) {
    app->compositorVersion = std::min(version, 4U);
    app->compositor = static_cast<wl_compositor *>(
        wl_registry_bind(registry, name, &wl_compositor_interface, app->compositorVersion));
  } else if (iface == wl_shm_interface.name) {
    app->shm = static_cast<wl_shm *>(
        wl_registry_bind(registry, name, &wl_shm_interface, 1U));
    wl_shm_add_listener(app->shm, &kShmListener, app);
  } else if (iface == zwlr_layer_shell_v1_interface.name) {
    app->layerShellVersion = std::min(version, 4U);
    app->layerShell = static_cast<zwlr_layer_shell_v1 *>(wl_registry_bind(
        registry, name, &zwlr_layer_shell_v1_interface, app->layerShellVersion));
  } else if (iface == wp_viewporter_interface.name) {
    app->viewporter = static_cast<wp_viewporter *>(
        wl_registry_bind(registry, name, &wp_viewporter_interface, 1U));
  } else if (iface == wl_output_interface.name) {
    auto out = std::make_unique<OutputSurface>();
    out->app = app;
    out->globalName = name;
    out->outputVersion = std::min(version, 4U);
    out->output = static_cast<wl_output *>(
        wl_registry_bind(registry, name, &wl_output_interface, out->outputVersion));
    wl_output_add_listener(out->output, &kOutputListener, out.get());
    if (out->outputVersion < 2U) {
      out->name = "output-" + std::to_string(name);
      out->doneReceived = true;
    }
    app->outputs.push_back(std::move(out));
  }
}

void registryGlobalRemove(void *data, wl_registry *, uint32_t name) {
  auto *app = static_cast<App *>(data);
  app->outputs.erase(
      std::remove_if(app->outputs.begin(), app->outputs.end(),
                     [name](const std::unique_ptr<OutputSurface> &out) {
                       return out->globalName == name;
                     }),
      app->outputs.end());
}

constexpr wl_registry_listener kRegistryListener = {registryGlobal, registryGlobalRemove};

void gcRetiredSlots(OutputSurface &out) {
  out.retiredSlots.erase(
      std::remove_if(out.retiredSlots.begin(), out.retiredSlots.end(),
                     [](const std::unique_ptr<ShmSlot> &slot) { return !slot->busy; }),
      out.retiredSlots.end());
}

ShmSlot *acquireSlot(OutputSurface &out, uint32_t width, uint32_t height,
                     uint32_t format) {
  gcRetiredSlots(out);
  for (auto &slot : out.slots) {
    if (slot && (slot->width != width || slot->height != height || slot->format != format)) {
      if (slot->busy) {
        slot->retireOnRelease = true;
        out.retiredSlots.push_back(std::move(slot));
      } else {
        slot.reset();
      }
    }
  }
  // Prefer slot 0; only lazily allocate slot 1 if compositor still holds slot 0
  // busy across commits. On wlroots/Hyprland/KWin wl_buffer.release typically
  // fires right after GPU upload so only one buffer is ever allocated.
  for (size_t i = 0; i < out.slots.size(); ++i) {
    if (!out.slots[i]) {
      out.slots[i] = allocateSlot(*out.app, width, height, format);
      return out.slots[i].get();
    }
    if (!out.slots[i]->busy) {
      return out.slots[i].get();
    }
  }
  return nullptr;
}

bool tryPresentOutput(OutputSurface &out, std::chrono::steady_clock::time_point now) {
  if (!out.configured || out.closed || !out.surface || out.framePending) {
    return false;
  }
  if (out.name.empty()) return false;

  const std::string shmName = out.app->shmPrefix + sanitizeOutputName(out.name);
  const bool needStat = !out.bridge.isOpen() ||
                        (now - out.lastStatCheck) >= std::chrono::milliseconds(200);
  if (needStat) {
    out.lastStatCheck = now;
    out.bridge.syncOpen(shmName);
  }
  if (!out.bridge.isOpen()) {
    if (out.surfaceHasBuffer) {
      if (out.frameCallback) {
        wl_callback_destroy(out.frameCallback);
        out.frameCallback = nullptr;
      }
      out.framePending = false;
      wl_surface_attach(out.surface, nullptr, 0, 0);
      wl_surface_commit(out.surface);
      out.surfaceHasBuffer = false;
      out.lastPresentedFrameNo = 0;
      out.lastPresentedDev = 0;
      out.lastPresentedIno = 0;
    }
    return false;
  }

  const BridgeHeader *hdr = out.bridge.header();
  if (!hdr || std::memcmp(hdr->magic, "ANIS", 4) != 0) return false;

  const uint64_t currentNo = loadBridgeFrameNo(hdr);
  if (currentNo == 0) return false;

  const bool sameSource =
      out.bridge.dev == out.lastPresentedDev && out.bridge.ino == out.lastPresentedIno;
  if (sameSource && currentNo == out.lastPresentedFrameNo && !out.forcePresent) {
    return false;
  }

  const uint32_t width = hdr->width;
  const uint32_t height = hdr->height;
  const uint32_t stride = hdr->stride;
  if (width < kMinFrameDim || width > kMaxFrameWidth ||
      height < kMinFrameDim || height > kMaxFrameHeight ||
      stride < width * 4U) {
    return false;
  }
  const uint64_t requiredBytes = sizeof(BridgeHeader) +
                                 static_cast<uint64_t>(stride) * height;
  if (requiredBytes > out.bridge.bytes) return false;

  bool needsSwizzle = false;
  const uint32_t format = out.app->preferredShmFormat(&needsSwizzle);
  ShmSlot *slot = acquireSlot(out, width, height, format);
  if (!slot) return false;

  const uint8_t *pixels = static_cast<const uint8_t *>(out.bridge.data) + sizeof(BridgeHeader);
  uint64_t stableNo = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const uint64_t before = loadBridgeFrameNo(hdr);
    if (before == 0) return false;
    if (needsSwizzle) {
      copyRgbaToXrgb(static_cast<uint8_t *>(slot->data), pixels, width, height, stride);
    } else {
      copyRgbaDirect(static_cast<uint8_t *>(slot->data), pixels, width, height, stride);
    }
    const uint64_t after = loadBridgeFrameNo(hdr);
    if (after == before) {
      stableNo = before;
      break;
    }
  }
  if (stableNo == 0) return false;

  if (out.viewport && out.configuredWidth > 0 && out.configuredHeight > 0) {
    wl_surface_set_buffer_scale(out.surface, 1);
    wp_viewport_set_destination(out.viewport,
                                static_cast<int32_t>(out.configuredWidth),
                                static_cast<int32_t>(out.configuredHeight));
  } else if (out.configuredWidth > 0 && out.configuredHeight > 0 &&
             width == out.configuredWidth * static_cast<uint32_t>(out.scale) &&
             height == out.configuredHeight * static_cast<uint32_t>(out.scale)) {
    wl_surface_set_buffer_scale(out.surface, out.scale);
  } else {
    wl_surface_set_buffer_scale(out.surface, 1);
  }

  wl_surface_attach(out.surface, slot->buffer, 0, 0);
  if (out.app->compositorVersion >= 4U) {
    wl_surface_damage_buffer(out.surface, 0, 0,
                             static_cast<int32_t>(width), static_cast<int32_t>(height));
  } else {
    wl_surface_damage(out.surface, 0, 0,
                      static_cast<int32_t>(out.configuredWidth ? out.configuredWidth : width),
                      static_cast<int32_t>(out.configuredHeight ? out.configuredHeight : height));
  }

  out.frameCallback = wl_surface_frame(out.surface);
  wl_callback_add_listener(out.frameCallback, &kFrameListener, &out);
  out.framePending = true;
  out.surfaceHasBuffer = true;
  slot->busy = true;
  wl_surface_commit(out.surface);

  out.lastPresentedFrameNo = stableNo;
  out.lastPresentedDev = out.bridge.dev;
  out.lastPresentedIno = out.bridge.ino;
  out.forcePresent = false;
  out.lastFramePresentedAt = now;
  return true;
}

void usage(const char *argv0) {
  std::cout
      << "Usage: " << argv0 << " [OPTIONS]\n"
      << "Presents /dev/shm/anispaper-<OUTPUT> frames on wlr-layer-shell compositors\n"
      << "(Hyprland, Sway, Niri, River, Labwc, Wayfire).\n\n"
      << "Options:\n"
      << "  --output NAME       Bind only the named wl_output\n"
      << "  --shm-prefix PREF   Override POSIX SHM prefix (default: /anispaper-)\n"
      << "  --force-xrgb        Force XRGB8888 swizzle path (testing)\n"
      << "  --verbose           Log lifecycle events to stderr\n"
      << "  --help              Show this help\n";
}

}  // namespace

int main(int argc, char **argv) {
  App app;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help") {
      usage(argv[0]);
      return 0;
    }
    if (arg == "--output" && i + 1 < argc) {
      app.filterOutput = argv[++i];
      continue;
    }
    if (arg == "--shm-prefix" && i + 1 < argc) {
      app.shmPrefix = argv[++i];
      if (app.shmPrefix.empty() || app.shmPrefix.front() != '/') {
        app.shmPrefix.insert(app.shmPrefix.begin(), '/');
      }
      continue;
    }
    if (arg == "--force-xrgb") {
      app.forceXrgb = true;
      continue;
    }
    if (arg == "--verbose") {
      app.verbose = true;
      continue;
    }
    std::cerr << "anis-paper-layer: unknown argument: " << arg << '\n';
    usage(argv[0]);
    return 64;
  }

  int sigPipe[2] = {-1, -1};
  if (::pipe2(sigPipe, O_CLOEXEC | O_NONBLOCK) != 0) {
    std::cerr << "anis-paper-layer: pipe2 failed: " << std::strerror(errno) << '\n';
    return 1;
  }
  g_signalPipeWrite = sigPipe[1];
  struct sigaction sa {};
  sa.sa_handler = handleSignal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);

  app.display = wl_display_connect(nullptr);
  if (!app.display) {
    std::cerr << "anis-paper-layer: wl_display_connect failed: "
              << std::strerror(errno) << '\n';
    ::close(sigPipe[0]);
    ::close(sigPipe[1]);
    return 2;
  }

  app.registry = wl_display_get_registry(app.display);
  wl_registry_add_listener(app.registry, &kRegistryListener, &app);
  if (wl_display_roundtrip(app.display) < 0 || wl_display_roundtrip(app.display) < 0) {
    std::cerr << "anis-paper-layer: initial Wayland roundtrip failed\n";
    wl_registry_destroy(app.registry);
    wl_display_disconnect(app.display);
    ::close(sigPipe[0]);
    ::close(sigPipe[1]);
    return 2;
  }

  if (!app.compositor || !app.shm || !app.layerShell) {
    std::cerr << "anis-paper-layer: compositor does not expose required globals"
              << " (compositor=" << (app.compositor != nullptr)
              << " shm=" << (app.shm != nullptr)
              << " zwlr_layer_shell_v1=" << (app.layerShell != nullptr) << ")\n";
    app.outputs.clear();
    if (app.viewporter) wp_viewporter_destroy(app.viewporter);
    if (app.layerShell) zwlr_layer_shell_v1_destroy(app.layerShell);
    if (app.shm) wl_shm_destroy(app.shm);
    if (app.compositor) wl_compositor_destroy(app.compositor);
    if (app.registry) wl_registry_destroy(app.registry);
    wl_display_disconnect(app.display);
    ::close(sigPipe[0]);
    ::close(sigPipe[1]);
    return 3;
  }

  // Ensure layer surfaces exist for outputs whose done event fired before
  // layerShell/compositor globals were bound.
  for (auto &out : app.outputs) {
    if (out->doneReceived) ensureLayerSurface(*out);
  }
  wl_display_flush(app.display);

  const int wlFd = wl_display_get_fd(app.display);
  while (app.running) {
    const auto now = std::chrono::steady_clock::now();
    bool anyActive = false;
    bool anyBridgeOpen = false;
    for (auto &out : app.outputs) {
      if (out->doneReceived && !out->layerSurface) ensureLayerSurface(*out);
      tryPresentOutput(*out, now);
      if (out->bridge.isOpen()) anyBridgeOpen = true;
      if (out->lastFramePresentedAt.time_since_epoch().count() > 0 &&
          (now - out->lastFramePresentedAt) < std::chrono::milliseconds(1000)) {
        anyActive = true;
      }
    }

    if (wl_display_dispatch_pending(app.display) < 0) {
      break;
    }

    bool flushWouldBlock = false;
    while (wl_display_flush(app.display) < 0) {
      if (errno == EAGAIN) {
        flushWouldBlock = true;
        break;
      }
      if (errno == EINTR) continue;
      app.running = false;
      break;
    }
    if (!app.running) break;

    if (wl_display_prepare_read(app.display) != 0) {
      continue;
    }

    const int pollTimeoutMs = anyActive ? 8 : (anyBridgeOpen ? 50 : 200);
    pollfd fds[2]{
        {wlFd, static_cast<short>(POLLIN | (flushWouldBlock ? POLLOUT : 0)), 0},
        {sigPipe[0], POLLIN, 0},
    };
    const int rc = ::poll(fds, 2, pollTimeoutMs);
    if (rc < 0) {
      wl_display_cancel_read(app.display);
      if (errno == EINTR) continue;
      break;
    }
    if (rc == 0) {
      wl_display_cancel_read(app.display);
      continue;
    }
    if ((fds[1].revents & POLLIN) != 0) {
      wl_display_cancel_read(app.display);
      app.running = false;
      break;
    }
    if ((fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      wl_display_cancel_read(app.display);
      break;
    }
    if ((fds[0].revents & POLLIN) != 0) {
      if (wl_display_read_events(app.display) < 0) {
        break;
      }
    } else {
      wl_display_cancel_read(app.display);
    }
  }

  app.outputs.clear();
  if (app.viewporter) wp_viewporter_destroy(app.viewporter);
  if (app.layerShell) zwlr_layer_shell_v1_destroy(app.layerShell);
  if (app.shm) wl_shm_destroy(app.shm);
  if (app.compositor) wl_compositor_destroy(app.compositor);
  if (app.registry) wl_registry_destroy(app.registry);
  wl_display_disconnect(app.display);
  g_signalPipeWrite = -1;
  ::close(sigPipe[0]);
  ::close(sigPipe[1]);
  return 0;
}
