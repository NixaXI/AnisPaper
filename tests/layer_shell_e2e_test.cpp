#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include "viewporter-server-protocol.h"
#include "wlr-layer-shell-unstable-v1-server-protocol.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

void check(bool cond, const char *expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    std::exit(1);
  }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

struct __attribute__((packed)) TestBridgeHeader {
  char magic[4];
  uint32_t width;
  uint32_t height;
  uint64_t frameNo;
  uint64_t timestampNs;
  uint32_t stride;
};

static_assert(sizeof(TestBridgeHeader) == 32);

struct TestBridge {
  std::string name;
  int fd{-1};
  void *data{MAP_FAILED};
  size_t bytes{};
  uint32_t width{};
  uint32_t height{};
  uint64_t seq{};

  ~TestBridge() { close(); }

  void open(const std::string &shmName, uint32_t w, uint32_t h) {
    close();
    name = shmName;
    width = w;
    height = h;
    bytes = sizeof(TestBridgeHeader) + static_cast<size_t>(w) * h * 4U;
    ::shm_unlink(name.c_str());
    fd = ::shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    CHECK(::ftruncate(fd, static_cast<off_t>(bytes)) == 0);
    data = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(data != MAP_FAILED);
    std::memset(data, 0, bytes);
    auto *hdr = static_cast<TestBridgeHeader *>(data);
    std::memcpy(hdr->magic, "ANIS", 4);
    hdr->width = w;
    hdr->height = h;
    hdr->stride = w * 4U;
    seq = 0;
  }

  void publishRgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    auto *hdr = static_cast<TestBridgeHeader *>(data);
    uint64_t zero = 0;
    __atomic_store(&hdr->frameNo, &zero, __ATOMIC_RELEASE);
    uint8_t *px = static_cast<uint8_t *>(data) + sizeof(TestBridgeHeader);
    const size_t total = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < total; ++i) {
      px[i * 4 + 0] = r;
      px[i * 4 + 1] = g;
      px[i * 4 + 2] = b;
      px[i * 4 + 3] = a;
    }
    ++seq;
    __atomic_store(&hdr->frameNo, &seq, __ATOMIC_RELEASE);
  }

  void close() {
    if (data != MAP_FAILED) {
      ::munmap(data, bytes);
      data = MAP_FAILED;
    }
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
    if (!name.empty()) {
      ::shm_unlink(name.c_str());
      name.clear();
    }
  }
};

struct OutputDesc {
  std::string name;
  uint32_t logicalW{};
  uint32_t logicalH{};
  int32_t scale{1};
};

struct SurfaceState {
  std::string outputName;
  wl_resource *surfaceRes{};
  wl_resource *layerRes{};
  uint32_t layer{999};
  std::string ns;
  uint32_t anchor{};
  int32_t exclusiveZone{0};
  uint32_t keyboardInteractivity{999};
  bool configureSent{false};
  bool configureAcked{false};
  int32_t viewportDstW{-1};
  int32_t viewportDstH{-1};

  wl_resource *pendingBuffer{};
  bool pendingAttachSet{false};
  wl_resource *pendingFrameCb{};

  int commitCount{0};
  int bufferCommitCount{0};
  int detachCount{0};
  uint32_t lastFormat{};
  int32_t lastBufW{};
  int32_t lastBufH{};
  uint8_t lastR{};
  uint8_t lastG{};
  uint8_t lastB{};
};

struct Compositor {
  wl_display *display{};
  wl_event_loop *loop{};
  std::vector<OutputDesc> outputs;
  std::vector<SurfaceState *> surfaces;
  uint32_t nextSerial{1};

  SurfaceState *findSurface(const std::string &name) {
    for (auto *s : surfaces) {
      if (s->outputName == name) return s;
    }
    return nullptr;
  }
};

struct OutputBinding {
  Compositor *comp{};
  OutputDesc desc;
};

// --- wl_region ---
void regionDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
void regionAdd(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
void regionSubtract(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
const struct wl_region_interface kRegionImpl = {regionDestroy, regionAdd, regionSubtract};

// --- wl_surface ---
void surfaceDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
void surfaceAttach(wl_client *, wl_resource *res, wl_resource *buffer, int32_t, int32_t) {
  auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
  st->pendingBuffer = buffer;
  st->pendingAttachSet = true;
}
void surfaceDamage(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
void surfaceFrame(wl_client *client, wl_resource *res, uint32_t callbackId) {
  auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
  wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, callbackId);
  st->pendingFrameCb = cb;
}
void surfaceSetOpaque(wl_client *, wl_resource *, wl_resource *) {}
void surfaceSetInput(wl_client *, wl_resource *, wl_resource *) {}
void surfaceSetBufferTransform(wl_client *, wl_resource *, int32_t) {}
void surfaceSetBufferScale(wl_client *, wl_resource *, int32_t) {}
void surfaceDamageBuffer(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
void surfaceOffset(wl_client *, wl_resource *, int32_t, int32_t) {}

void surfaceCommit(wl_client *, wl_resource *res) {
  auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
  ++st->commitCount;

  if (st->layerRes && !st->configureSent) {
    // Find configured logical size for this output.
    uint32_t w = 640, h = 480;
    auto *comp = static_cast<Compositor *>(wl_resource_get_user_data(st->layerRes));
    for (const auto &o : comp->outputs) {
      if (o.name == st->outputName) {
        w = o.logicalW;
        h = o.logicalH;
        break;
      }
    }
    st->configureSent = true;
    zwlr_layer_surface_v1_send_configure(st->layerRes, comp->nextSerial++, w, h);
  }

  if (st->pendingAttachSet) {
    st->pendingAttachSet = false;
    if (st->pendingBuffer == nullptr) {
      ++st->detachCount;
    } else {
      wl_shm_buffer *shmBuf = wl_shm_buffer_get(st->pendingBuffer);
      CHECK(shmBuf != nullptr);
      wl_shm_buffer_begin_access(shmBuf);
      const uint32_t fmt = wl_shm_buffer_get_format(shmBuf);
      const int32_t bw = wl_shm_buffer_get_width(shmBuf);
      const int32_t bh = wl_shm_buffer_get_height(shmBuf);
      const auto *bytes = static_cast<const uint8_t *>(wl_shm_buffer_get_data(shmBuf));
      st->lastFormat = fmt;
      st->lastBufW = bw;
      st->lastBufH = bh;
      if (fmt == WL_SHM_FORMAT_XBGR8888 || fmt == WL_SHM_FORMAT_ABGR8888) {
        st->lastR = bytes[0];
        st->lastG = bytes[1];
        st->lastB = bytes[2];
      } else {
        // XRGB8888 / ARGB8888 on little-endian: bytes are B, G, R, A/X.
        st->lastB = bytes[0];
        st->lastG = bytes[1];
        st->lastR = bytes[2];
      }
      wl_shm_buffer_end_access(shmBuf);
      ++st->bufferCommitCount;
      // Like wlroots/Hyprland, release buffer right after GPU upload.
      wl_buffer_send_release(st->pendingBuffer);
    }
    st->pendingBuffer = nullptr;
  }

  if (st->pendingFrameCb) {
    wl_callback_send_done(st->pendingFrameCb, 1);
    wl_resource_destroy(st->pendingFrameCb);
    st->pendingFrameCb = nullptr;
  }
}

const struct wl_surface_interface kSurfaceImpl = {
    surfaceDestroy,            surfaceAttach,          surfaceDamage,
    surfaceFrame,              surfaceSetOpaque,       surfaceSetInput,
    surfaceCommit,             surfaceSetBufferTransform, surfaceSetBufferScale,
    surfaceDamageBuffer,       surfaceOffset,          nullptr,
};

// --- wl_compositor ---
void compositorCreateSurface(wl_client *client, wl_resource *res, uint32_t id) {
  auto *comp = static_cast<Compositor *>(wl_resource_get_user_data(res));
  auto *st = new SurfaceState();
  wl_resource *surf =
      wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(res), id);
  st->surfaceRes = surf;
  wl_resource_set_implementation(surf, &kSurfaceImpl, st, nullptr);
  comp->surfaces.push_back(st);
}
void compositorCreateRegion(wl_client *client, wl_resource *res, uint32_t id) {
  wl_resource *reg =
      wl_resource_create(client, &wl_region_interface, wl_resource_get_version(res), id);
  wl_resource_set_implementation(reg, &kRegionImpl, nullptr, nullptr);
}
const struct wl_compositor_interface kCompositorImpl = {
    compositorCreateSurface, compositorCreateRegion, nullptr};

void bindCompositor(wl_client *client, void *data, uint32_t version, uint32_t id) {
  wl_resource *res = wl_resource_create(client, &wl_compositor_interface, version, id);
  wl_resource_set_implementation(res, &kCompositorImpl, data, nullptr);
}

// --- wl_output ---
void outputRelease(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
const struct wl_output_interface kOutputImpl = {outputRelease};

void bindOutput(wl_client *client, void *data, uint32_t version, uint32_t id) {
  auto *binding = static_cast<OutputBinding *>(data);
  wl_resource *res = wl_resource_create(client, &wl_output_interface, version, id);
  wl_resource_set_implementation(res, &kOutputImpl, binding, nullptr);
  wl_output_send_geometry(res, 0, 0, 500, 300, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                          "AnisTest", binding->desc.name.c_str(), WL_OUTPUT_TRANSFORM_NORMAL);
  wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT,
                      static_cast<int32_t>(binding->desc.logicalW * binding->desc.scale),
                      static_cast<int32_t>(binding->desc.logicalH * binding->desc.scale),
                      60000);
  if (version >= 2) wl_output_send_scale(res, binding->desc.scale);
  if (version >= 4) wl_output_send_name(res, binding->desc.name.c_str());
  if (version >= 2) wl_output_send_done(res);
}

// --- wp_viewport / wp_viewporter ---
void viewportDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
void viewportSetSource(wl_client *, wl_resource *, wl_fixed_t, wl_fixed_t,
                       wl_fixed_t, wl_fixed_t) {}
void viewportSetDestination(wl_client *, wl_resource *res, int32_t w, int32_t h) {
  auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
  st->viewportDstW = w;
  st->viewportDstH = h;
}
const struct wp_viewport_interface kViewportImpl = {viewportDestroy, viewportSetSource,
                                                    viewportSetDestination};

void viewporterDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
void viewporterGetViewport(wl_client *client, wl_resource *res, uint32_t id,
                           wl_resource *surfaceRes) {
  auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(surfaceRes));
  wl_resource *vp =
      wl_resource_create(client, &wp_viewport_interface, wl_resource_get_version(res), id);
  wl_resource_set_implementation(vp, &kViewportImpl, st, nullptr);
}
const struct wp_viewporter_interface kViewporterImpl = {viewporterDestroy,
                                                        viewporterGetViewport};
void bindViewporter(wl_client *client, void *data, uint32_t version, uint32_t id) {
  wl_resource *res = wl_resource_create(client, &wp_viewporter_interface, version, id);
  wl_resource_set_implementation(res, &kViewporterImpl, data, nullptr);
}

// --- zwlr_layer_surface_v1 / zwlr_layer_shell_v1 ---
SurfaceState *findByLayerRes(Compositor *comp, wl_resource *layerRes) {
  for (auto *s : comp->surfaces) {
    if (s->layerRes == layerRes) return s;
  }
  return nullptr;
}
void lsSetSize(wl_client *, wl_resource *, uint32_t, uint32_t) {}
void lsSetAnchor(wl_client *, wl_resource *res, uint32_t anchor) {
  auto *comp = static_cast<Compositor *>(wl_resource_get_user_data(res));
  if (auto *s = findByLayerRes(comp, res)) s->anchor = anchor;
}
void lsSetExclusiveZone(wl_client *, wl_resource *res, int32_t zone) {
  auto *comp = static_cast<Compositor *>(wl_resource_get_user_data(res));
  if (auto *s = findByLayerRes(comp, res)) s->exclusiveZone = zone;
}
void lsSetMargin(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
void lsSetKeyboardInteractivity(wl_client *, wl_resource *res, uint32_t mode) {
  auto *comp = static_cast<Compositor *>(wl_resource_get_user_data(res));
  if (auto *s = findByLayerRes(comp, res)) s->keyboardInteractivity = mode;
}
void lsGetPopup(wl_client *, wl_resource *, wl_resource *) {}
void lsAckConfigure(wl_client *, wl_resource *res, uint32_t) {
  auto *comp = static_cast<Compositor *>(wl_resource_get_user_data(res));
  if (auto *s = findByLayerRes(comp, res)) s->configureAcked = true;
}
void lsDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
void lsSetLayer(wl_client *, wl_resource *res, uint32_t layer) {
  auto *comp = static_cast<Compositor *>(wl_resource_get_user_data(res));
  if (auto *s = findByLayerRes(comp, res)) s->layer = layer;
}

const struct zwlr_layer_surface_v1_interface kLayerSurfaceImpl = {
    lsSetSize, lsSetAnchor, lsSetExclusiveZone, lsSetMargin,
    lsSetKeyboardInteractivity, lsGetPopup, lsAckConfigure, lsDestroy,
    lsSetLayer, nullptr};

void layerShellGetSurface(wl_client *client, wl_resource *res, uint32_t id,
                          wl_resource *surfaceRes, wl_resource *outputRes,
                          uint32_t layer, const char *ns) {
  auto *comp = static_cast<Compositor *>(wl_resource_get_user_data(res));
  auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(surfaceRes));
  st->layer = layer;
  st->ns = ns ? ns : "";
  if (outputRes) {
    auto *binding = static_cast<OutputBinding *>(wl_resource_get_user_data(outputRes));
    st->outputName = binding->desc.name;
  }
  wl_resource *ls = wl_resource_create(client, &zwlr_layer_surface_v1_interface,
                                       wl_resource_get_version(res), id);
  st->layerRes = ls;
  wl_resource_set_implementation(ls, &kLayerSurfaceImpl, comp, nullptr);
}
void layerShellDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
const struct zwlr_layer_shell_v1_interface kLayerShellImpl = {layerShellGetSurface,
                                                              layerShellDestroy};

void bindLayerShell(wl_client *client, void *data, uint32_t version, uint32_t id) {
  wl_resource *res = wl_resource_create(client, &zwlr_layer_shell_v1_interface, version, id);
  wl_resource_set_implementation(res, &kLayerShellImpl, data, nullptr);
}

void runScenario(const std::string &clientBin, const std::string &elfLoader,
                 bool forceXrgb) {
  Compositor comp;
  comp.display = wl_display_create();
  CHECK(comp.display != nullptr);
  comp.loop = wl_display_get_event_loop(comp.display);
  CHECK(wl_display_init_shm(comp.display) == 0);
  wl_display_add_shm_format(comp.display, WL_SHM_FORMAT_XBGR8888);

  const std::string sockName = "anispaper-e2e-" + std::to_string(::getpid()) +
                               (forceXrgb ? "-xrgb" : "-xbgr");
  CHECK(wl_display_add_socket(comp.display, sockName.c_str()) == 0);

  wl_global_create(comp.display, &wl_compositor_interface, 4, &comp, bindCompositor);
  wl_global_create(comp.display, &zwlr_layer_shell_v1_interface, 4, &comp, bindLayerShell);
  wl_global_create(comp.display, &wp_viewporter_interface, 1, &comp, bindViewporter);

  OutputBinding out1{&comp, {"DP-1", 1280, 720, 1}};
  OutputBinding out2{&comp, {"HDMI-A-1", 320, 240, 1}};
  comp.outputs.push_back(out1.desc);
  comp.outputs.push_back(out2.desc);
  wl_global_create(comp.display, &wl_output_interface, 4, &out1, bindOutput);
  wl_global_create(comp.display, &wl_output_interface, 4, &out2, bindOutput);

  const std::string prefix = "/anispaper-test-" + std::to_string(::getpid()) +
                             (forceXrgb ? "-x-" : "-d-");
  TestBridge dp1Bridge;
  TestBridge hdmiBridge;
  // DP-1 bridge is 1920x1080 while logical output is 1280x720 (tests wp_viewporter!).
  dp1Bridge.open(prefix + "DP-1", 1920, 1080);
  dp1Bridge.publishRgba(0x12, 0x34, 0x56);
  hdmiBridge.open(prefix + "HDMI-A-1", 320, 240);
  hdmiBridge.publishRgba(0xAA, 0xBB, 0xCC);

  const pid_t child = ::fork();
  CHECK(child >= 0);
  if (child == 0) {
    ::setenv("WAYLAND_DISPLAY", sockName.c_str(), 1);
    std::vector<const char *> args;
    if (!elfLoader.empty()) args.push_back(elfLoader.c_str());
    args.push_back(clientBin.c_str());
    args.push_back("--shm-prefix");
    args.push_back(prefix.c_str());
    if (forceXrgb) args.push_back("--force-xrgb");
    args.push_back(nullptr);
    ::execv(args[0], const_cast<char *const *>(args.data()));
    ::_exit(127);
  }

  auto pumpUntil = [&](auto pred, int timeoutMs = 4000) -> bool {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!pred() && std::chrono::steady_clock::now() < deadline) {
      wl_display_flush_clients(comp.display);
      wl_event_loop_dispatch(comp.loop, 15);
    }
    wl_display_flush_clients(comp.display);
    return pred();
  };

  // 1. Both outputs present Frame 1 with exact colors, layer=BACKGROUND, exclusive_zone=-1.
  CHECK(pumpUntil([&] {
    auto *s1 = comp.findSurface("DP-1");
    auto *s2 = comp.findSurface("HDMI-A-1");
    return s1 && s2 && s1->bufferCommitCount >= 1 && s2->bufferCommitCount >= 1;
  }));

  SurfaceState *dp1 = comp.findSurface("DP-1");
  SurfaceState *hdmi = comp.findSurface("HDMI-A-1");
  CHECK(dp1->layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND);
  CHECK(dp1->ns == "anispaper");
  CHECK(dp1->exclusiveZone == -1);
  CHECK(dp1->keyboardInteractivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  CHECK(dp1->configureAcked);
  CHECK(dp1->viewportDstW == 1280 && dp1->viewportDstH == 720);
  CHECK(dp1->lastBufW == 1920 && dp1->lastBufH == 1080);
  CHECK(dp1->lastR == 0x12 && dp1->lastG == 0x34 && dp1->lastB == 0x56);
  CHECK(hdmi->lastR == 0xAA && hdmi->lastG == 0xBB && hdmi->lastB == 0xCC);
  if (forceXrgb) {
    CHECK(dp1->lastFormat == WL_SHM_FORMAT_XRGB8888);
  } else {
    CHECK(dp1->lastFormat == WL_SHM_FORMAT_XBGR8888);
  }

  // 2. Publish Frame 2 on DP-1 -> new pixels arrive.
  const int prevCommits = dp1->bufferCommitCount;
  dp1Bridge.publishRgba(0xFE, 0xDC, 0xBA);
  CHECK(pumpUntil([&] { return dp1->bufferCommitCount > prevCommits; }));
  CHECK(dp1->lastR == 0xFE && dp1->lastG == 0xDC && dp1->lastB == 0xBA);

  // 3. Reopen DP-1 bridge with new inode and size -> client detects inode change.
  const int beforeReopen = dp1->bufferCommitCount;
  dp1Bridge.open(prefix + "DP-1", 640, 360);
  dp1Bridge.publishRgba(0x01, 0x99, 0xEE);
  CHECK(pumpUntil([&] { return dp1->bufferCommitCount > beforeReopen; }));
  CHECK(dp1->lastBufW == 640 && dp1->lastBufH == 360);
  CHECK(dp1->lastR == 0x01 && dp1->lastG == 0x99 && dp1->lastB == 0xEE);

  // 4. Close HDMI-A-1 bridge (wallpaper stopped) -> client detaches buffer cleanly.
  hdmiBridge.close();
  CHECK(pumpUntil([&] { return hdmi->detachCount >= 1; }));

  // Clean shutdown via SIGTERM.
  ::kill(child, SIGTERM);
  int status = 0;
  CHECK(::waitpid(child, &status, 0) == child);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  dp1Bridge.close();
  for (auto *s : comp.surfaces) delete s;
  wl_display_destroy(comp.display);
}

}  // namespace

int main(int argc, char **argv) {
  CHECK(argc >= 2);
  const std::string clientBin = argv[1];
  const std::string elfLoader = argc >= 3 ? argv[2] : "";

  runScenario(clientBin, elfLoader, false);
  runScenario(clientBin, elfLoader, true);
  std::printf("layer_shell_e2e_test: PASS (XBGR8888 direct + XRGB8888 swizzle + viewporter + hot-reopen + detach)\n");
  return 0;
}
