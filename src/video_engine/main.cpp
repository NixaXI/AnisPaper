// anis-paper-video-engine — lean, zero-Qt, zero-OpenGL, zero-libmpv video
// wallpaper renderer child.
//
// Decodes video via FFmpeg (preferring VA-API DRM hardware decode + direct
// libva VPP crop/scale/RGBA conversion with zero OpenGL/Mesa/libmpv overhead,
// and falling back cleanly to FFmpeg software decode + libswscale when VA-API
// is unavailable or a codec/profile is unsupported).  Frames land directly in
// the double-buffered POSIX SHM transport (/anispaper-scene-<pid>), using the
// exact SceneTransportHeader v1 wire ABI consumed by IsolatedRenderer and
// FrameBridge.  Audio is decoded and opened via PulseAudio/PipeWire lazily
// only when volume > 0 and an audio stream exists.

#include <cstddef>
#include <cstdio>
#include <jpeglib.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#ifdef ANISPAPER_HAVE_VAAPI
#include <libavutil/hwcontext_vaapi.h>
#include <va/va.h>
#include <va/va_vpp.h>
#endif
}

namespace {

using SteadyClock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------
// Signal self-pipe (async-signal-safe wakeup for poll())
// ---------------------------------------------------------------------------
int g_signalPipeWrite = -1;
std::atomic<bool> g_stopSignal{false};

void handleTermSignal(int) {
  g_stopSignal.store(true, std::memory_order_release);
  if (g_signalPipeWrite >= 0) {
    const char b = 1;
    (void)::write(g_signalPipeWrite, &b, 1);
  }
}

// ---------------------------------------------------------------------------
// JSON / stdout helpers (protocol matches IsolatedRenderer)
// ---------------------------------------------------------------------------
void emitJson(const std::string &line) {
  ::fwrite(line.c_str(), 1, line.size(), stdout);
  ::fputc('\n', stdout);
  ::fflush(stdout);
}

std::string jsonEscape(const std::string &in) {
  std::string out;
  out.reserve(in.size() + 16);
  for (const char c : in) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default: out += c; break;
    }
  }
  return out;
}

void emitFatal(const std::string &message) {
  emitJson("{\"event\":\"fatal\",\"message\":\"" + jsonEscape(message) + "\"}");
}

void emitReady() {
  emitJson("{\"event\":\"ready\",\"renderer\":\"video\"}");
}

bool benchRenderFramesEnabled() {
  static const bool enabled = [] {
    const char *v = std::getenv("ANISPAPER_BENCH_RENDER_FRAMES");
    return v && std::strcmp(v, "1") == 0;
  }();
  return enabled;
}

bool benchSkipPublishEnabled() {
  static const bool enabled = [] {
    const char *v = std::getenv("ANISPAPER_BENCH_SKIP_FRAME_PUBLISH");
    return v && std::strcmp(v, "1") == 0;
  }();
  return enabled;
}

// ---------------------------------------------------------------------------
// Binary SHM transport (exact SceneTransportHeader v1 ABI, 2 slots)
// ---------------------------------------------------------------------------
constexpr uint32_t kTransportVersion = 1;
constexpr uint32_t kTransportFormatRgba8888 = 1;
constexpr uint32_t kTransportBuffers = 2;

struct SceneTransportHeader {
  char magic[4];       // "ANST"
  uint32_t version;
  uint64_t frameNo;    // acquire/release publication counter
  uint64_t timestampNs;
  uint32_t writeIndex; // slot holding frameNo
  uint32_t width;
  uint32_t height;
  uint32_t stride;     // bytes per row
  uint32_t format;     // 1 = RGBA8888
  uint32_t buffers;    // slot count
  uint32_t reserved[4];
};

static_assert(sizeof(SceneTransportHeader) == 64,
              "SceneTransportHeader ABI must remain 64 bytes");

uint64_t monotonicNs() {
  timespec stamp{};
  if (::clock_gettime(CLOCK_MONOTONIC, &stamp) != 0) return 0;
  return static_cast<uint64_t>(stamp.tv_sec) * 1000000000ULL +
         static_cast<uint64_t>(stamp.tv_nsec);
}

struct VideoTransport {
  std::string name;
  int fd = -1;
  void *mapping = nullptr;
  size_t mappingSize = 0;
  SceneTransportHeader *header = nullptr;
  uint8_t *slotBase = nullptr;
  size_t slotBytes = 0;
  int width = 0;
  int height = 0;
  uint32_t stride = 0;
  uint64_t frameNo = 0;

  bool create(int w, int h) {
    destroy();
    if (w < 64 || h < 64 || w > 3840 || h > 2160) return false;
    slotBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
    mappingSize = sizeof(SceneTransportHeader) + slotBytes * kTransportBuffers;
    name = "/anispaper-scene-" + std::to_string(::getpid());
    fd = ::shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0 && errno == EEXIST) {
      ::shm_unlink(name.c_str());
      fd = ::shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    }
    if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(mappingSize)) != 0) {
      destroy();
      return false;
    }
    mapping = ::mmap(nullptr, mappingSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
      mapping = nullptr;
      destroy();
      return false;
    }
    header = static_cast<SceneTransportHeader *>(mapping);
    std::memset(header, 0, sizeof(*header));
    std::memcpy(header->magic, "ANST", 4);
    header->version = kTransportVersion;
    header->width = static_cast<uint32_t>(w);
    header->height = static_cast<uint32_t>(h);
    header->stride = static_cast<uint32_t>(w) * 4;
    header->format = kTransportFormatRgba8888;
    header->buffers = kTransportBuffers;
    __atomic_store_n(&header->frameNo, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&header->writeIndex, 0U, __ATOMIC_RELEASE);
    header->timestampNs = monotonicNs();
    slotBase = static_cast<uint8_t *>(mapping) + sizeof(SceneTransportHeader);
    width = w;
    height = h;
    stride = header->stride;
    frameNo = 0;
    return true;
  }

  uint8_t *nextSlot(uint64_t *outSeq) const {
    const uint64_t next = frameNo + 1;
    if (outSeq) *outSeq = next;
    return slotBase + static_cast<size_t>(next % kTransportBuffers) * slotBytes;
  }

  void publish(uint64_t seq) {
    header->timestampNs = monotonicNs();
    __atomic_store_n(&header->writeIndex,
                     static_cast<uint32_t>(seq % kTransportBuffers),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&header->frameNo, seq, __ATOMIC_RELEASE);
    frameNo = seq;
  }

  bool isActive() const { return mapping != nullptr; }

  void destroy() {
    if (mapping) {
      ::munmap(mapping, mappingSize);
      mapping = nullptr;
    }
    header = nullptr;
    slotBase = nullptr;
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
    if (!name.empty()) {
      ::shm_unlink(name.c_str());
      name.clear();
    }
    mappingSize = 0;
    slotBytes = 0;
    width = 0;
    height = 0;
    stride = 0;
    frameNo = 0;
  }

  ~VideoTransport() { destroy(); }
};

// Direct writer into the daemon-owned /anispaper-<OUTPUT> FrameBridge SHM.
// Exact 32-byte FrameHeader ABI from src/bridge/frame_protocol.h.
// Never creates or unlinks the SHM object; the daemon retains ownership.
struct __attribute__((packed)) DirectBridgeHeader {
  char magic[4];
  uint32_t width;
  uint32_t height;
  uint64_t frameNo;
  uint64_t timestampNs;
  uint32_t stride;
};

static_assert(sizeof(DirectBridgeHeader) == 32,
              "DirectBridgeHeader ABI must match FrameHeader (32 bytes)");

struct DirectBridgeWriter {
  std::string name;
  int fd = -1;
  void *mapping = nullptr;
  size_t mappingSize = 0;
  DirectBridgeHeader *header = nullptr;
  uint8_t *pixels = nullptr;
  uint64_t lastPublished = 0;
  bool inWrite = false;

  uint64_t loadFrameNo() const {
    if (!header) return 0;
    uint64_t v = 0;
    __atomic_load(&header->frameNo, &v, __ATOMIC_ACQUIRE);
    return v;
  }
  void storeFrameNo(uint64_t v) {
    if (!header) return;
    __atomic_store(&header->frameNo, &v, __ATOMIC_RELEASE);
  }

  bool open(const std::string &path, int w, int h) {
    destroy();
    if (path.rfind("/anispaper-", 0) != 0 || path.find('/', 1) != std::string::npos) {
      return false;
    }
    if (w < 64 || h < 64 || w > 3840 || h > 2160) return false;
    const size_t expectedPayload =
        static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
    const size_t expectedTotal = sizeof(DirectBridgeHeader) + expectedPayload;
    fd = ::shm_open(path.c_str(), O_RDWR | O_CLOEXEC, 0);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < expectedTotal) {
      destroy();
      return false;
    }
    mappingSize = static_cast<size_t>(st.st_size);
    mapping = ::mmap(nullptr, mappingSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
      mapping = nullptr;
      destroy();
      return false;
    }
    header = static_cast<DirectBridgeHeader *>(mapping);
    if (std::memcmp(header->magic, "ANIS", 4) != 0 ||
        header->width != static_cast<uint32_t>(w) ||
        header->height != static_cast<uint32_t>(h) ||
        header->stride != static_cast<uint32_t>(w) * 4U) {
      destroy();
      return false;
    }
    name = path;
    pixels = static_cast<uint8_t *>(mapping) + sizeof(DirectBridgeHeader);
    lastPublished = loadFrameNo();
    inWrite = false;
    return true;
  }

  bool isActive() const { return mapping != nullptr; }

  uint8_t *beginWrite(uint64_t *outSeq) {
    const uint64_t wire = loadFrameNo();
    if (wire > lastPublished) lastPublished = wire;
    const uint64_t next = lastPublished + 1;
    if (outSeq) *outSeq = next;
    storeFrameNo(0);
    inWrite = true;
    return pixels;
  }

  void commitWrite(uint64_t seq) {
    if (!header) return;
    header->timestampNs = monotonicNs();
    storeFrameNo(seq);
    lastPublished = seq;
    inWrite = false;
  }

  void abortWrite() {
    if (!header || !inWrite) return;
    storeFrameNo(lastPublished);
    inWrite = false;
  }

  void destroy() {
    if (inWrite) abortWrite();
    if (mapping) {
      ::munmap(mapping, mappingSize);
      mapping = nullptr;
    }
    header = nullptr;
    pixels = nullptr;
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
    name.clear();
    mappingSize = 0;
    lastPublished = 0;
    inWrite = false;
  }

  ~DirectBridgeWriter() { destroy(); }
};

// ---------------------------------------------------------------------------
// JPEG / base64 fallback (only when ANISPAPER_CHILD_SHM_TRANSPORT=0)
// ---------------------------------------------------------------------------
std::string base64Encode(const uint8_t *data, size_t length) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((length + 2) / 3) * 4);
  for (size_t i = 0; i < length; i += 3) {
    const unsigned int triple =
        (static_cast<unsigned int>(data[i]) << 16) |
        (i + 1 < length ? static_cast<unsigned int>(data[i + 1]) << 8 : 0U) |
        (i + 2 < length ? static_cast<unsigned int>(data[i + 2]) : 0U);
    out += kTable[(triple >> 18) & 0x3F];
    out += kTable[(triple >> 12) & 0x3F];
    out += (i + 1 < length) ? kTable[(triple >> 6) & 0x3F] : '=';
    out += (i + 2 < length) ? kTable[triple & 0x3F] : '=';
  }
  return out;
}

std::string encodeRgbaJpeg(const uint8_t *rgba, int width, int height, int quality,
                           std::vector<uint8_t> &rgbScratch) {
  const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
  rgbScratch.resize(pixels * 3);
  for (size_t i = 0; i < pixels; ++i) {
    rgbScratch[i * 3 + 0] = rgba[i * 4 + 0];
    rgbScratch[i * 3 + 1] = rgba[i * 4 + 1];
    rgbScratch[i * 3 + 2] = rgba[i * 4 + 2];
  }
  jpeg_compress_struct cinfo{};
  jpeg_error_mgr jerr{};
  cinfo.err = jpeg_std_error(&jerr);
  jpeg_create_compress(&cinfo);
  unsigned char *outBuffer = nullptr;
  unsigned long outSize = 0;
  jpeg_mem_dest(&cinfo, &outBuffer, &outSize);
  cinfo.image_width = static_cast<JDIMENSION>(width);
  cinfo.image_height = static_cast<JDIMENSION>(height);
  cinfo.input_components = 3;
  cinfo.in_color_space = JCS_RGB;
  jpeg_set_defaults(&cinfo);
  jpeg_set_quality(&cinfo, quality, TRUE);
  jpeg_start_compress(&cinfo, TRUE);
  const size_t rowStride = static_cast<size_t>(width) * 3;
  while (cinfo.next_scanline < cinfo.image_height) {
    JSAMPROW row = const_cast<JSAMPROW>(
        rgbScratch.data() + static_cast<size_t>(cinfo.next_scanline) * rowStride);
    jpeg_write_scanlines(&cinfo, &row, 1);
  }
  jpeg_finish_compress(&cinfo);
  std::string result(reinterpret_cast<char *>(outBuffer), outSize);
  jpeg_destroy_compress(&cinfo);
  ::free(outBuffer);
  return result;
}

// ---------------------------------------------------------------------------
// Scaling geometry (cover / fit / stretch) with SAR support
// ---------------------------------------------------------------------------
enum class ScaleMode { Cover, Fit, Stretch };

struct Rect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

struct ScalePlan {
  Rect src;
  Rect dst;
  bool needsLetterbox = false;
};

ScalePlan computeScalePlan(int srcW, int srcH, AVRational sar,
                           int outW, int outH, ScaleMode mode) {
  ScalePlan plan;
  plan.src = {0, 0, srcW, srcH};
  plan.dst = {0, 0, outW, outH};
  if (srcW <= 0 || srcH <= 0 || outW <= 0 || outH <= 0 ||
      mode == ScaleMode::Stretch) {
    return plan;
  }
  double dar = static_cast<double>(srcW) / static_cast<double>(srcH);
  if (sar.num > 0 && sar.den > 0) {
    dar *= static_cast<double>(sar.num) / static_cast<double>(sar.den);
  }
  const double outAr = static_cast<double>(outW) / static_cast<double>(outH);
  if (std::abs(dar - outAr) < 1e-4) {
    return plan;
  }
  if (mode == ScaleMode::Cover) {
    if (dar > outAr) {
      // Source wider than output: crop horizontally
      int cropW = static_cast<int>(std::lround(static_cast<double>(srcW) * (outAr / dar)));
      cropW = std::clamp(cropW & ~1, 2, srcW);
      int cropX = ((srcW - cropW) / 2) & ~1;
      plan.src = {cropX, 0, cropW, srcH};
    } else {
      // Source taller than output: crop vertically
      int cropH = static_cast<int>(std::lround(static_cast<double>(srcH) * (dar / outAr)));
      cropH = std::clamp(cropH & ~1, 2, srcH);
      int cropY = ((srcH - cropH) / 2) & ~1;
      plan.src = {0, cropY, srcW, cropH};
    }
    return plan;
  }
  // Fit mode: letterbox inside outW x outH on #0A0D14
  plan.needsLetterbox = true;
  if (dar > outAr) {
    int fitH = static_cast<int>(std::lround(static_cast<double>(outW) / dar));
    fitH = std::clamp(fitH, 2, outH);
    plan.dst = {0, (outH - fitH) / 2, outW, fitH};
  } else {
    int fitW = static_cast<int>(std::lround(static_cast<double>(outH) * dar));
    fitW = std::clamp(fitW, 2, outW);
    plan.dst = {(outW - fitW) / 2, 0, fitW, outH};
  }
  return plan;
}

void fillLetterboxBars(uint8_t *rgba, int outW, int outH, const Rect &dst) {
  static constexpr uint8_t kBg[4] = {0x0A, 0x0D, 0x14, 0xFF};
  const auto fillRect = [&](int rx, int ry, int rw, int rh) {
    if (rw <= 0 || rh <= 0) return;
    for (int y = ry; y < ry + rh; ++y) {
      uint8_t *row = rgba + (static_cast<size_t>(y) * outW + rx) * 4;
      for (int x = 0; x < rw; ++x) {
        std::memcpy(row + static_cast<size_t>(x) * 4, kBg, 4);
      }
    }
  };
  fillRect(0, 0, outW, dst.y);
  fillRect(0, dst.y + dst.h, outW, outH - (dst.y + dst.h));
  fillRect(0, dst.y, dst.x, dst.h);
  fillRect(dst.x + dst.w, dst.y, outW - (dst.x + dst.w), dst.h);
}

// ---------------------------------------------------------------------------
// Lazy PulseAudio / PipeWire playback (dlopen libpulse-simple.so.0 ONLY when
// volume > 0 and an audio stream exists — zero audio libs/threads when muted!)
// ---------------------------------------------------------------------------
class LazyPulseAudio {
 public:
  // Minimal ABI matching <pulse/sample.h> and <pulse/simple.h>
  struct pa_sample_spec {
    int format;       // PA_SAMPLE_FLOAT32LE = 5
    uint32_t rate;
    uint8_t channels;
  };
  struct pa_buffer_attr {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
  };
  struct pa_simple;

  using FnNew = pa_simple *(*)(const char *, const char *, int, const char *,
                               const char *, const pa_sample_spec *, const void *,
                               const pa_buffer_attr *, int *);
  using FnFree = void (*)(pa_simple *);
  using FnWrite = int (*)(pa_simple *, const void *, size_t, int *);
  using FnFlush = int (*)(pa_simple *, int *);

  static constexpr int kPaStreamPlayback = 1;
  static constexpr int kPaSampleFloat32Le = 5;
  static constexpr uint32_t kSampleRate = 48000;
  static constexpr uint8_t kChannels = 2;
  // Cap buffered audio to ~250ms (48000 * 2 * 4 * 0.25 = 96 KB)
  static constexpr size_t kMaxQueuedFloats = kSampleRate * kChannels / 4;

  LazyPulseAudio() = default;
  ~LazyPulseAudio() { close(); }

  void setVolume(double v) {
    volume_.store(static_cast<float>(std::clamp(v, 0.0, 1.0)),
                  std::memory_order_relaxed);
  }

  bool isOpen() const { return active_.load(std::memory_order_acquire); }

  bool open() {
    if (isOpen()) return true;
    if (!loadLibrary()) return false;
    pa_sample_spec ss{kPaSampleFloat32Le, kSampleRate, kChannels};
    pa_buffer_attr attr{};
    attr.maxlength = static_cast<uint32_t>(-1);
    attr.tlength = kSampleRate * kChannels * sizeof(float) / 10;  // ~100ms
    attr.prebuf = static_cast<uint32_t>(-1);
    attr.minreq = static_cast<uint32_t>(-1);
    attr.fragsize = static_cast<uint32_t>(-1);
    int err = 0;
    pa_simple *stream =
        fnNew_(nullptr, "AnisPaper", kPaStreamPlayback, nullptr,
               "Wallpaper Audio", &ss, nullptr, &attr, &err);
    if (!stream) return false;
    stream_ = stream;
    stopThread_.store(false, std::memory_order_release);
    active_.store(true, std::memory_order_release);
    writerThread_ = std::thread([this] { writerLoop(); });
    return true;
  }

  void push(const float *samples, size_t floatCount) {
    if (!isOpen() || floatCount == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.size() + floatCount > kMaxQueuedFloats) {
      // Drop oldest samples to stay bounded and synced with video
      const size_t excess = (queue_.size() + floatCount) - kMaxQueuedFloats;
      if (excess >= queue_.size()) {
        queue_.clear();
      } else {
        queue_.erase(queue_.begin(), queue_.begin() + static_cast<ptrdiff_t>(excess));
      }
    }
    const float vol = volume_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < floatCount; ++i) {
      queue_.push_back(samples[i] * vol);
    }
    cv_.notify_one();
  }

  void flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    flushRequested_ = true;
    cv_.notify_one();
  }

  void close() {
    if (!active_.exchange(false, std::memory_order_acq_rel)) return;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopThread_.store(true, std::memory_order_release);
      queue_.clear();
      cv_.notify_all();
    }
    if (writerThread_.joinable()) {
      writerThread_.join();
    }
    if (stream_ && fnFree_) {
      if (fnFlush_) {
        int err = 0;
        fnFlush_(stream_, &err);
      }
      fnFree_(stream_);
      stream_ = nullptr;
    }
  }

 private:
  bool loadLibrary() {
    if (lib_) return true;
    if (loadFailed_) return false;
    lib_ = ::dlopen("libpulse-simple.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lib_) lib_ = ::dlopen("libpulse-simple.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lib_) {
      loadFailed_ = true;
      return false;
    }
    fnNew_ = reinterpret_cast<FnNew>(::dlsym(lib_, "pa_simple_new"));
    fnFree_ = reinterpret_cast<FnFree>(::dlsym(lib_, "pa_simple_free"));
    fnWrite_ = reinterpret_cast<FnWrite>(::dlsym(lib_, "pa_simple_write"));
    fnFlush_ = reinterpret_cast<FnFlush>(::dlsym(lib_, "pa_simple_flush"));
    if (!fnNew_ || !fnFree_ || !fnWrite_) {
      ::dlclose(lib_);
      lib_ = nullptr;
      loadFailed_ = true;
      return false;
    }
    return true;
  }

  void writerLoop() {
    std::vector<float> chunk;
    chunk.reserve(4096);
    while (true) {
      bool doFlush = false;
      chunk.clear();
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] {
          return stopThread_.load(std::memory_order_acquire) ||
                 flushRequested_ || !queue_.empty();
        });
        if (stopThread_.load(std::memory_order_acquire)) break;
        if (flushRequested_) {
          flushRequested_ = false;
          doFlush = true;
        }
        const size_t take = std::min<size_t>(queue_.size(), 4096);
        if (take > 0) {
          chunk.assign(queue_.begin(), queue_.begin() + static_cast<ptrdiff_t>(take));
          queue_.erase(queue_.begin(), queue_.begin() + static_cast<ptrdiff_t>(take));
        }
      }
      if (doFlush && fnFlush_ && stream_) {
        int err = 0;
        fnFlush_(stream_, &err);
      }
      if (!chunk.empty() && stream_) {
        int err = 0;
        if (fnWrite_(stream_, chunk.data(), chunk.size() * sizeof(float), &err) < 0) {
          break;
        }
      }
    }
  }

  void *lib_ = nullptr;
  bool loadFailed_ = false;
  FnNew fnNew_ = nullptr;
  FnFree fnFree_ = nullptr;
  FnWrite fnWrite_ = nullptr;
  FnFlush fnFlush_ = nullptr;
  pa_simple *stream_ = nullptr;
  std::atomic<bool> active_{false};
  std::atomic<bool> stopThread_{false};
  std::atomic<float> volume_{0.0f};
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<float> queue_;
  bool flushRequested_ = false;
  std::thread writerThread_;
};

// ---------------------------------------------------------------------------
// VA-API VPP direct hardware crop + scale + YUV->RGBA (no OpenGL, no avfilter)
// ---------------------------------------------------------------------------
#ifdef ANISPAPER_HAVE_VAAPI
class VaVppPipeline {
 public:
  enum class Mode { None, Rgba, Nv12 };

  ~VaVppPipeline() { destroy(); }

  bool init(VADisplay display, int outW, int outH) {
    destroy();
    dpy_ = display;
    outW_ = outW;
    outH_ = outH;

    int numEntry = vaMaxNumEntrypoints(dpy_);
    if (numEntry <= 0) return false;
    std::vector<VAEntrypoint> eps(static_cast<size_t>(numEntry));
    if (vaQueryConfigEntrypoints(dpy_, VAProfileNone, eps.data(), &numEntry) !=
        VA_STATUS_SUCCESS) {
      return false;
    }
    bool hasVpp = false;
    for (int i = 0; i < numEntry; ++i) {
      if (eps[static_cast<size_t>(i)] == VAEntrypointVideoProc) {
        hasVpp = true;
        break;
      }
    }
    if (!hasVpp) return false;

    if (vaCreateConfig(dpy_, VAProfileNone, VAEntrypointVideoProc, nullptr, 0,
                       &cfg_) != VA_STATUS_SUCCESS) {
      return false;
    }

    int numFmts = vaMaxNumImageFormats(dpy_);
    std::vector<VAImageFormat> fmts(static_cast<size_t>(std::max(0, numFmts)));
    if (numFmts > 0 &&
        vaQueryImageFormats(dpy_, fmts.data(), &numFmts) != VA_STATUS_SUCCESS) {
      numFmts = 0;
    }

    // Prefer exact byte-order RGBA8888 (R=byte0, G=byte1, B=byte2, A=byte3).
    // On little-endian x86_64 that corresponds to masks R=0x000000ff,
    // G=0x0000ff00, B=0x00ff0000, A=0xff000000.
    auto tryFormat = [&](uint32_t fourcc, unsigned int rtFmt,
                         bool requireRgbaMasks, Mode targetMode) -> bool {
      VAImageFormat chosen{};
      bool found = false;
      for (int i = 0; i < numFmts; ++i) {
        const auto &f = fmts[static_cast<size_t>(i)];
        if (f.fourcc != fourcc) continue;
        if (requireRgbaMasks &&
            (f.bits_per_pixel != 32 || f.red_mask != 0x000000ffu ||
             f.green_mask != 0x0000ff00u || f.blue_mask != 0x00ff0000u)) {
          continue;
        }
        chosen = f;
        found = true;
        break;
      }
      if (!found) return false;
      VASurfaceAttrib attr{};
      attr.type = VASurfaceAttribPixelFormat;
      attr.flags = VA_SURFACE_ATTRIB_SETTABLE;
      attr.value.type = VAGenericValueTypeInteger;
      attr.value.value.i = static_cast<int>(fourcc);
      VASurfaceID surf = VA_INVALID_SURFACE;
      if (vaCreateSurfaces(dpy_, rtFmt, static_cast<unsigned int>(outW),
                           static_cast<unsigned int>(outH), &surf, 1, &attr,
                           1) != VA_STATUS_SUCCESS) {
        return false;
      }
      VAContextID ctx = VA_INVALID_ID;
      if (vaCreateContext(dpy_, cfg_, outW, outH, VA_PROGRESSIVE, &surf, 1,
                          &ctx) != VA_STATUS_SUCCESS) {
        vaDestroySurfaces(dpy_, &surf, 1);
        return false;
      }
      VAImage img{};
      if (vaCreateImage(dpy_, &chosen, outW, outH, &img) != VA_STATUS_SUCCESS) {
        vaDestroyContext(dpy_, ctx);
        vaDestroySurfaces(dpy_, &surf, 1);
        return false;
      }
      outSurf_ = surf;
      ctx_ = ctx;
      img_ = img;
      hasImg_ = true;
      mode_ = targetMode;
      return true;
    };

    if (tryFormat(VA_FOURCC_RGBA, VA_RT_FORMAT_RGB32, true, Mode::Rgba)) {
      return true;
    }
    if (tryFormat(VA_FOURCC_NV12, VA_RT_FORMAT_YUV420, false, Mode::Nv12)) {
      return true;
    }
    destroy();
    return false;
  }

  Mode mode() const { return mode_; }

  bool process(VASurfaceID inSurf, const ScalePlan &plan,
               AVColorSpace colorspace, AVColorRange range, int srcHeight,
               int rotationDeg, uint8_t *dstRgba, SwsContext **sws,
               DirectBridgeWriter *directBridge = nullptr,
               uint64_t *directSeq = nullptr) {
    if (mode_ == Mode::None || !dpy_) return false;
    VAProcPipelineParameterBuffer param{};
    VARectangle srcRect{
        static_cast<int16_t>(plan.src.x), static_cast<int16_t>(plan.src.y),
        static_cast<uint16_t>(plan.src.w), static_cast<uint16_t>(plan.src.h)};
    VARectangle dstRect{
        static_cast<int16_t>(plan.dst.x), static_cast<int16_t>(plan.dst.y),
        static_cast<uint16_t>(plan.dst.w), static_cast<uint16_t>(plan.dst.h)};
    param.surface = inSurf;
    param.surface_region = &srcRect;
    param.output_region = &dstRect;
    // ARGB 0xff0a0d14 -> opaque #0A0D14 matching FrameBridge letterbox
    param.output_background_color = 0xff0a0d14u;
    param.filter_flags = VA_FILTER_SCALING_HQ;
    if (colorspace == AVCOL_SPC_BT709 ||
        (colorspace == AVCOL_SPC_UNSPECIFIED && srcHeight >= 720)) {
      param.surface_color_standard = VAProcColorStandardBT709;
    } else if (colorspace == AVCOL_SPC_BT2020_NCL ||
               colorspace == AVCOL_SPC_BT2020_CL) {
      param.surface_color_standard = VAProcColorStandardBT2020;
    } else {
      param.surface_color_standard = VAProcColorStandardBT601;
    }
    param.input_color_properties.color_range =
        (range == AVCOL_RANGE_JPEG) ? VA_SOURCE_RANGE_FULL
                                    : VA_SOURCE_RANGE_REDUCED;
    if (rotationDeg == 90) param.rotation_state = VA_ROTATION_90;
    else if (rotationDeg == 180) param.rotation_state = VA_ROTATION_180;
    else if (rotationDeg == 270) param.rotation_state = VA_ROTATION_270;
    else param.rotation_state = VA_ROTATION_NONE;

    VABufferID buf = VA_INVALID_ID;
    if (vaCreateBuffer(dpy_, ctx_, VAProcPipelineParameterBufferType,
                       sizeof(param), 1, &param, &buf) != VA_STATUS_SUCCESS) {
      return false;
    }
    VAStatus st = vaBeginPicture(dpy_, ctx_, outSurf_);
    if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(dpy_, ctx_, &buf, 1);
    if (st == VA_STATUS_SUCCESS) st = vaEndPicture(dpy_, ctx_);
    vaDestroyBuffer(dpy_, buf);
    if (st != VA_STATUS_SUCCESS) return false;

    if (vaSyncSurface(dpy_, outSurf_) != VA_STATUS_SUCCESS) return false;
    if (vaGetImage(dpy_, outSurf_, 0, 0, static_cast<unsigned int>(outW_),
                   static_cast<unsigned int>(outH_),
                   img_.image_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    void *mapped = nullptr;
    if (vaMapBuffer(dpy_, img_.buf, &mapped) != VA_STATUS_SUCCESS || !mapped) {
      return false;
    }
    if (directBridge) {
      // Only mark the output bridge busy after VA-API sync and mapping succeed,
      // keeping the frameNo == 0 window down to the sub-millisecond pixel copy.
      dstRgba = directBridge->beginWrite(directSeq);
    }
    const uint8_t *base = static_cast<const uint8_t *>(mapped);
    bool ok = true;
    if (mode_ == Mode::Rgba) {
      const size_t rowBytes = static_cast<size_t>(outW_) * 4;
      const size_t pitch = static_cast<size_t>(img_.pitches[0]);
      const uint8_t *src = base + img_.offsets[0];
      if (!alphaChecked_) {
        alphaChecked_ = true;
        // Guard against drivers that leave alpha=0 in RGB32 surfaces.
        // Force alpha=255 during copy if needed.
        const uint8_t sampleA = src[(static_cast<size_t>(outH_) / 2) * pitch +
                                    (static_cast<size_t>(outW_) / 2) * 4 + 3];
        forceOpaqueAlpha_ = (sampleA != 0xFF);
      }
      if (!forceOpaqueAlpha_ && pitch == rowBytes) {
        std::memcpy(dstRgba, src, rowBytes * static_cast<size_t>(outH_));
      } else if (!forceOpaqueAlpha_) {
        for (int y = 0; y < outH_; ++y) {
          std::memcpy(dstRgba + static_cast<size_t>(y) * rowBytes,
                      src + static_cast<size_t>(y) * pitch, rowBytes);
        }
      } else {
        for (int y = 0; y < outH_; ++y) {
          const uint8_t *srow = src + static_cast<size_t>(y) * pitch;
          uint8_t *drow = dstRgba + static_cast<size_t>(y) * rowBytes;
          std::memcpy(drow, srow, rowBytes);
          for (int x = 0; x < outW_; ++x) drow[static_cast<size_t>(x) * 4 + 3] = 0xFF;
        }
      }
    } else {
      *sws = sws_getCachedContext(*sws, outW_, outH_, AV_PIX_FMT_NV12,
                                  outW_, outH_, AV_PIX_FMT_RGBA, SWS_FAST_BILINEAR,
                                  nullptr, nullptr, nullptr);
      if (!*sws) {
        ok = false;
      } else {
        const int cs = (colorspace == AVCOL_SPC_BT470BG ||
                        colorspace == AVCOL_SPC_SMPTE170M ||
                        (colorspace == AVCOL_SPC_UNSPECIFIED && srcHeight < 720))
                           ? SWS_CS_ITU601
                           : SWS_CS_ITU709;
        sws_setColorspaceDetails(*sws, sws_getCoefficients(cs),
                                 range == AVCOL_RANGE_JPEG ? 1 : 0,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1, 0,
                                 1 << 16, 1 << 16);
        const uint8_t *srcData[4] = {base + img_.offsets[0],
                                     base + img_.offsets[1], nullptr, nullptr};
        int srcStride[4] = {static_cast<int>(img_.pitches[0]),
                            static_cast<int>(img_.pitches[1]), 0, 0};
        uint8_t *dstData[4] = {dstRgba, nullptr, nullptr, nullptr};
        int dstStride[4] = {outW_ * 4, 0, 0, 0};
        sws_scale(*sws, srcData, srcStride, 0, outH_, dstData, dstStride);
      }
    }
    vaUnmapBuffer(dpy_, img_.buf);
    if (ok && plan.needsLetterbox) {
      // Some VA-API drivers (including Mesa radeonsi) ignore
      // output_background_color and leave letterbox areas transparent black.
      // Fill the exact #0A0D14 letterbox bars deterministically.
      fillLetterboxBars(dstRgba, outW_, outH_, plan.dst);
    }
    if (directBridge) {
      if (ok) directBridge->commitWrite(directSeq ? *directSeq : 0);
      else directBridge->abortWrite();
    }
    return ok;
  }

  void destroy() {
    if (dpy_) {
      if (hasImg_) vaDestroyImage(dpy_, img_.image_id);
      if (ctx_ != VA_INVALID_ID) vaDestroyContext(dpy_, ctx_);
      if (outSurf_ != VA_INVALID_SURFACE) vaDestroySurfaces(dpy_, &outSurf_, 1);
      if (cfg_ != VA_INVALID_ID) vaDestroyConfig(dpy_, cfg_);
    }
    dpy_ = nullptr;
    cfg_ = VA_INVALID_ID;
    ctx_ = VA_INVALID_ID;
    outSurf_ = VA_INVALID_SURFACE;
    hasImg_ = false;
    mode_ = Mode::None;
    alphaChecked_ = false;
    forceOpaqueAlpha_ = false;
  }

 private:
  VADisplay dpy_ = nullptr;
  VAConfigID cfg_ = VA_INVALID_ID;
  VAContextID ctx_ = VA_INVALID_ID;
  VASurfaceID outSurf_ = VA_INVALID_SURFACE;
  VAImage img_{};
  bool hasImg_ = false;
  int outW_ = 0;
  int outH_ = 0;
  Mode mode_ = Mode::None;
  bool alphaChecked_ = false;
  bool forceOpaqueAlpha_ = false;
};

AVPixelFormat selectVaapiPixelFormat(AVCodecContext *,
                                     const AVPixelFormat *pixFmts) {
  for (const AVPixelFormat *p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
    if (*p == AV_PIX_FMT_VAAPI) return *p;
  }
  // Fallback to first non-HW format offered by FFmpeg when codec/profile is
  // not supported in hardware (e.g., 10-bit H.264 Hi10P, VP8, MJPEG).
  for (const AVPixelFormat *p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
    if (*p != AV_PIX_FMT_VAAPI && *p != AV_PIX_FMT_VDPAU &&
        *p != AV_PIX_FMT_CUDA && *p != AV_PIX_FMT_DRM_PRIME) {
      return *p;
    }
  }
  return pixFmts[0];
}
#endif  // ANISPAPER_HAVE_VAAPI

// ---------------------------------------------------------------------------
// Software crop + scale + YUV->RGBA straight into destination RGBA buffer
// ---------------------------------------------------------------------------
bool swScaleIntoRgba(const AVFrame *src, uint8_t *dstRgba, int outW, int outH,
                     const ScalePlan &plan, SwsContext **sws) {
  const AVPixelFormat fmt = static_cast<AVPixelFormat>(src->format);
  const bool canDirectCrop =
      (plan.src.x == 0 && plan.src.y == 0 &&
       plan.src.w == src->width && plan.src.h == src->height) ||
      fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P ||
      fmt == AV_PIX_FMT_YUV420P10LE || fmt == AV_PIX_FMT_P010LE ||
      fmt == AV_PIX_FMT_NV12 || fmt == AV_PIX_FMT_NV21 ||
      fmt == AV_PIX_FMT_YUV444P || fmt == AV_PIX_FMT_RGBA ||
      fmt == AV_PIX_FMT_BGRA || fmt == AV_PIX_FMT_RGB24 ||
      fmt == AV_PIX_FMT_BGR24;

  const uint8_t *srcData[4] = {src->data[0], src->data[1], src->data[2],
                               src->data[3]};
  int srcStride[4] = {src->linesize[0], src->linesize[1], src->linesize[2],
                      src->linesize[3]};
  int inW = src->width;
  int inH = src->height;

  if (canDirectCrop &&
      (plan.src.x != 0 || plan.src.y != 0 || plan.src.w != src->width ||
       plan.src.h != src->height)) {
    const int cx = plan.src.x & ~1;
    const int cy = plan.src.y & ~1;
    inW = std::clamp(plan.src.w & ~1, 2, src->width - cx);
    inH = std::clamp(plan.src.h & ~1, 2, src->height - cy);
    if (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P) {
      srcData[0] += static_cast<size_t>(cy) * srcStride[0] + cx;
      srcData[1] += static_cast<size_t>(cy / 2) * srcStride[1] + (cx / 2);
      srcData[2] += static_cast<size_t>(cy / 2) * srcStride[2] + (cx / 2);
    } else if (fmt == AV_PIX_FMT_YUV420P10LE) {
      srcData[0] += static_cast<size_t>(cy) * srcStride[0] + cx * 2;
      srcData[1] += static_cast<size_t>(cy / 2) * srcStride[1] + cx;
      srcData[2] += static_cast<size_t>(cy / 2) * srcStride[2] + cx;
    } else if (fmt == AV_PIX_FMT_P010LE) {
      srcData[0] += static_cast<size_t>(cy) * srcStride[0] + cx * 2;
      srcData[1] += static_cast<size_t>(cy / 2) * srcStride[1] + cx * 2;
    } else if (fmt == AV_PIX_FMT_NV12 || fmt == AV_PIX_FMT_NV21) {
      srcData[0] += static_cast<size_t>(cy) * srcStride[0] + cx;
      srcData[1] += static_cast<size_t>(cy / 2) * srcStride[1] + cx;
    } else if (fmt == AV_PIX_FMT_YUV444P) {
      srcData[0] += static_cast<size_t>(cy) * srcStride[0] + cx;
      srcData[1] += static_cast<size_t>(cy) * srcStride[1] + cx;
      srcData[2] += static_cast<size_t>(cy) * srcStride[2] + cx;
    } else if (fmt == AV_PIX_FMT_RGBA || fmt == AV_PIX_FMT_BGRA) {
      srcData[0] += static_cast<size_t>(cy) * srcStride[0] + cx * 4;
    } else if (fmt == AV_PIX_FMT_RGB24 || fmt == AV_PIX_FMT_BGR24) {
      srcData[0] += static_cast<size_t>(cy) * srcStride[0] + cx * 3;
    }
  }

  const int flags =
      (inW == plan.dst.w && inH == plan.dst.h) ? SWS_POINT : SWS_BILINEAR;
  *sws = sws_getCachedContext(*sws, inW, inH, fmt, plan.dst.w, plan.dst.h,
                              AV_PIX_FMT_RGBA, flags, nullptr, nullptr, nullptr);
  if (!*sws) return false;

  int cs = SWS_CS_ITU709;
  if (src->colorspace == AVCOL_SPC_BT470BG ||
      src->colorspace == AVCOL_SPC_SMPTE170M ||
      (src->colorspace == AVCOL_SPC_UNSPECIFIED && src->height < 720)) {
    cs = SWS_CS_ITU601;
  } else if (src->colorspace == AVCOL_SPC_BT2020_NCL ||
             src->colorspace == AVCOL_SPC_BT2020_CL) {
    cs = SWS_CS_BT2020;
  }
  const int srcRange = (src->color_range == AVCOL_RANGE_JPEG ||
                        fmt == AV_PIX_FMT_YUVJ420P)
                           ? 1
                           : 0;
  sws_setColorspaceDetails(*sws, sws_getCoefficients(cs), srcRange,
                           sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16,
                           1 << 16);

  if (plan.needsLetterbox) {
    fillLetterboxBars(dstRgba, outW, outH, plan.dst);
  }
  uint8_t *dstOffset =
      dstRgba + (static_cast<size_t>(plan.dst.y) * outW + plan.dst.x) * 4;
  uint8_t *dstData[4] = {dstOffset, nullptr, nullptr, nullptr};
  int dstStride[4] = {outW * 4, 0, 0, 0};
  sws_scale(*sws, srcData, srcStride, 0, inH, dstData, dstStride);
  return true;
}

// ---------------------------------------------------------------------------
// Minimal JSON field extractors for stdin commands
// ---------------------------------------------------------------------------
double extractJsonNumber(const std::string &line, const char *key,
                         double fallback) {
  const auto pos = line.find(key);
  if (pos == std::string::npos) return fallback;
  const auto colon = line.find(':', pos + std::strlen(key));
  if (colon == std::string::npos) return fallback;
  const char *start = line.c_str() + colon + 1;
  while (*start == ' ' || *start == '\t') ++start;
  char *end = nullptr;
  errno = 0;
  const double v = std::strtod(start, &end);
  if (errno != 0 || end == start || !std::isfinite(v)) return fallback;
  return v;
}

bool parseBoundedInt(const char *s, int low, int high, int *out) {
  if (!s || !*s) return false;
  char *end = nullptr;
  errno = 0;
  const long v = std::strtol(s, &end, 10);
  if (errno != 0 || end == s || *end != '\0' || v < low || v > high) return false;
  *out = static_cast<int>(v);
  return true;
}

bool parseBoundedDouble(const char *s, double low, double high, double *out) {
  if (!s || !*s) return false;
  char *end = nullptr;
  errno = 0;
  const double v = std::strtod(s, &end);
  if (errno != 0 || end == s || *end != '\0' || !std::isfinite(v) || v < low ||
      v > high) {
    return false;
  }
  *out = v;
  return true;
}

int streamRotationDegrees(const AVStream *st) {
  if (!st || !st->codecpar) return 0;
#if LIBAVCODEC_VERSION_MAJOR >= 60
  const AVPacketSideData *sd = av_packet_side_data_get(
      st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data,
      AV_PKT_DATA_DISPLAYMATRIX);
  const uint8_t *matrix = sd ? sd->data : nullptr;
#else
  const uint8_t *matrix = nullptr;
#endif
  if (!matrix) return 0;
  const double theta = -av_display_rotation_get(
      reinterpret_cast<const int32_t *>(matrix));
  if (!std::isfinite(theta)) return 0;
  int deg = static_cast<int>(std::lround(theta)) % 360;
  if (deg < 0) deg += 360;
  if (deg >= 45 && deg < 135) return 90;
  if (deg >= 135 && deg < 225) return 180;
  if (deg >= 225 && deg < 315) return 270;
  return 0;
}

// ---------------------------------------------------------------------------
// Complete video engine session
// ---------------------------------------------------------------------------
struct Options {
  std::string file;
  int width = 0;
  int height = 0;
  int fps = 60;
  double volume = 0.0;
  double speed = 1.0;
  bool loop = true;
  ScaleMode scaleMode = ScaleMode::Cover;
  std::string bridgeShm;
};

class VideoEngine {
 public:
  explicit VideoEngine(Options opt, int signalReadFd)
      : opt_(std::move(opt)), signalReadFd_(signalReadFd) {
    fpsCap_ = opt_.fps;
    volume_ = opt_.volume;
  }

  ~VideoEngine() { cleanup(); }

  int run() {
    if (!openMedia()) {
      emitFatal(lastError_.empty() ? "unable to open video source" : lastError_);
      return 2;
    }

    const char *shmEnv = std::getenv("ANISPAPER_CHILD_SHM_TRANSPORT");
    const bool wantShm = !(shmEnv && std::strcmp(shmEnv, "0") == 0);
    if (wantShm && !benchSkipPublishEnabled() && !opt_.bridgeShm.empty() &&
        directBridge_.open(opt_.bridgeShm, opt_.width, opt_.height)) {
      emitJson("{\"event\":\"direct-bridge\",\"path\":\"" +
               jsonEscape(directBridge_.name) + "\"}");
    } else if (wantShm && transport_.create(opt_.width, opt_.height)) {
      emitJson("{\"event\":\"transport\",\"path\":\"" +
               jsonEscape(transport_.name) + "\",\"width\":" +
               std::to_string(transport_.width) + ",\"height\":" +
               std::to_string(transport_.height) + ",\"stride\":" +
               std::to_string(transport_.stride) + ",\"buffers\":" +
               std::to_string(kTransportBuffers) + "}");
    } else if (wantShm) {
      std::fprintf(stderr,
                   "anispaper video-engine: shm transport unavailable, "
                   "falling back to JPEG over JSON\n");
      std::fflush(stderr);
    }
    emitReady();

    logStartupDiagnostics();

    // Main decode + present loop
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    AVFrame *swFrame = av_frame_alloc();
    AVFrame *audioFrame = av_frame_alloc();
    std::vector<uint8_t> jpegRgbaScratch;
    std::vector<uint8_t> jpegRgbScratch;
    std::vector<float> audioOutBuf;

    if (!pkt || !frame || !swFrame || !audioFrame) {
      av_frame_free(&audioFrame);
      av_frame_free(&swFrame);
      av_frame_free(&frame);
      av_packet_free(&pkt);
      emitFatal("video frame allocation failed");
      return 2;
    }

    bool firstFrameProduced = false;
    bool eofReached = false;
    bool haveOrigin = false;
    SteadyClock::time_point originTp{};
    double firstPtsSec = 0.0;
    double lastPtsSec = 0.0;
    double nextAllowedPublishSec = -1.0;
    uint64_t decodedIndex = 0;
    uint64_t benchFrames = 0;
    SteadyClock::time_point benchEpoch{};
    SteadyClock::time_point lastBenchReport{};

    const auto resetClock = [&] {
      haveOrigin = false;
      nextAllowedPublishSec = -1.0;
    };

    const auto publishCurrentRgba = [&](uint8_t *rgbaBuf, uint64_t shmSeq) {
      if (benchRenderFramesEnabled()) {
        const auto now = SteadyClock::now();
        if (benchFrames == 0) {
          benchEpoch = now;
          lastBenchReport = now;
        }
        ++benchFrames;
        if (std::chrono::duration<double>(now - lastBenchReport).count() >= 30.0) {
          const double s = std::chrono::duration<double>(now - benchEpoch).count();
          std::fprintf(stderr,
                       "bench_render_frames phase=periodic frames=%llu "
                       "elapsed_s=%.3f fps=%.2f\n",
                       static_cast<unsigned long long>(benchFrames), s,
                       s > 0.0 ? static_cast<double>(benchFrames) / s : 0.0);
          std::fflush(stderr);
          lastBenchReport = now;
        }
      }
      if (benchSkipPublishEnabled()) return;
      if (directBridge_.isActive()) {
        emitJson("{\"event\":\"frame\",\"direct\":true,\"seq\":" +
                 std::to_string(shmSeq) + ",\"width\":" +
                 std::to_string(opt_.width) + ",\"height\":" +
                 std::to_string(opt_.height) + ",\"fallback\":false}");
      } else if (transport_.isActive()) {
        transport_.publish(shmSeq);
        emitJson("{\"event\":\"frame\",\"shm\":true,\"seq\":" +
                 std::to_string(shmSeq) + ",\"width\":" +
                 std::to_string(opt_.width) + ",\"height\":" +
                 std::to_string(opt_.height) + ",\"fallback\":false}");
      } else {
        const std::string jpeg =
            encodeRgbaJpeg(rgbaBuf, opt_.width, opt_.height, 82, jpegRgbScratch);
        const std::string b64 = base64Encode(
            reinterpret_cast<const uint8_t *>(jpeg.data()), jpeg.size());
        emitJson("{\"event\":\"frame\",\"jpeg\":\"" + b64 + "\",\"width\":" +
                 std::to_string(opt_.width) + ",\"height\":" +
                 std::to_string(opt_.height) + ",\"fallback\":false}");
      }
    };

    const auto handleDecodedVideoFrame = [&](AVFrame *vf) -> bool {
      // Compute PTS in seconds
      double ptsSec = 0.0;
      const int64_t ts = vf->best_effort_timestamp;
      if (ts != AV_NOPTS_VALUE) {
        ptsSec = static_cast<double>(ts) * av_q2d(vstream_->time_base);
      } else {
        ptsSec = static_cast<double>(decodedIndex) / sourceFps_;
      }
      ++decodedIndex;

      if (!haveOrigin) {
        haveOrigin = true;
        originTp = SteadyClock::now();
        firstPtsSec = ptsSec;
        lastPtsSec = ptsSec;
        nextAllowedPublishSec = 0.0;
      }

      double relSec = (ptsSec - firstPtsSec) / opt_.speed;
      if (relSec < -0.5) {
        // Non-monotonic timestamp jump (wrap/edit list) -> re-anchor clock
        originTp = SteadyClock::now();
        firstPtsSec = ptsSec;
        relSec = 0.0;
        nextAllowedPublishSec = 0.0;
      }
      lastPtsSec = ptsSec;

      // FPS cap skipping: skip VPP/download/sws_scale on frames that fall
      // before our fpsCap grid! For 4K60 capped to 30 FPS this halves GPU VPP,
      // PCIe bandwidth, and SHM writes while keeping decoder DPB intact.
      const double minInterval = 1.0 / static_cast<double>(std::clamp(fpsCap_, 1, 60));
      if (firstFrameProduced && relSec + 0.0008 < nextAllowedPublishSec) {
        return true;
      }

      // Pace smoothly on monotonic clock while remaining responsive to stdin/SIGTERM
      const auto targetTp =
          originTp + std::chrono::duration_cast<SteadyClock::duration>(
                         std::chrono::duration<double>(relSec));
      while (running_ && !g_stopSignal.load(std::memory_order_acquire) &&
             !paused_) {
        const auto now = SteadyClock::now();
        if (now >= targetTp) {
          // If severely behind (>250ms, e.g. system suspend), re-anchor cleanly
          if (std::chrono::duration<double>(now - targetTp).count() > 0.25) {
            originTp = now;
            firstPtsSec = ptsSec;
            relSec = 0.0;
            nextAllowedPublishSec = 0.0;
          }
          break;
        }
        const auto remMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(targetTp - now)
                .count();
        pollControl(static_cast<int>(std::clamp<long long>(remMs, 1, 50)));
      }
      if (!running_ || g_stopSignal.load(std::memory_order_acquire) || paused_) {
        return false;
      }

      // Advance publish gate on a steady grid
      if (nextAllowedPublishSec < 0.0 || relSec - nextAllowedPublishSec > minInterval * 2.0) {
        nextAllowedPublishSec = relSec + minInterval;
      } else {
        nextAllowedPublishSec += minInterval;
      }

      // Acquire destination buffer (direct output bridge, SHM slot, or fallback)
      uint64_t shmSeq = 0;
      uint8_t *dstRgba = nullptr;
      const bool useDirect = directBridge_.isActive();
      if (useDirect) {
        dstRgba = directBridge_.pixels;
      } else if (transport_.isActive()) {
        dstRgba = transport_.nextSlot(&shmSeq);
      } else {
        jpegRgbaScratch.resize(static_cast<size_t>(opt_.width) *
                               static_cast<size_t>(opt_.height) * 4);
        dstRgba = jpegRgbaScratch.data();
      }

      const AVRational sar =
          vf->sample_aspect_ratio.num > 0 ? vf->sample_aspect_ratio
                                          : vstream_->sample_aspect_ratio;
      const ScalePlan plan = computeScalePlan(
          vf->width, vf->height, sar, opt_.width, opt_.height, opt_.scaleMode);

      bool converted = false;
#ifdef ANISPAPER_HAVE_VAAPI
      if (vf->format == AV_PIX_FMT_VAAPI) {
        if (vpp_.mode() != VaVppPipeline::Mode::None) {
          const VASurfaceID surf =
              static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(vf->data[3]));
          converted = vpp_.process(surf, plan, vf->colorspace, vf->color_range,
                                   vf->height, rotationDeg_, dstRgba, &sws_,
                                   useDirect ? &directBridge_ : nullptr,
                                   useDirect ? &shmSeq : nullptr);
        }
        if (!converted) {
          av_frame_unref(swFrame);
          swFrame->format = AV_PIX_FMT_NV12;
          if (av_hwframe_transfer_data(swFrame, vf, 0) >= 0) {
            swFrame->colorspace = vf->colorspace;
            swFrame->color_range = vf->color_range;
            if (useDirect) dstRgba = directBridge_.beginWrite(&shmSeq);
            converted = swScaleIntoRgba(swFrame, dstRgba, opt_.width,
                                        opt_.height, plan, &sws_);
            if (useDirect) {
              if (converted) directBridge_.commitWrite(shmSeq);
              else directBridge_.abortWrite();
            }
          }
          av_frame_unref(swFrame);
        }
      }
#endif
      if (!converted && vf->format != AV_PIX_FMT_VAAPI) {
        if (useDirect) dstRgba = directBridge_.beginWrite(&shmSeq);
        converted = swScaleIntoRgba(vf, dstRgba, opt_.width, opt_.height, plan,
                                    &sws_);
        if (useDirect) {
          if (converted) directBridge_.commitWrite(shmSeq);
          else directBridge_.abortWrite();
        }
      }
      if (!converted) return false;

      publishCurrentRgba(dstRgba, shmSeq);
      firstFrameProduced = true;
      return true;
    };

    while (running_ && !g_stopSignal.load(std::memory_order_acquire)) {
      pollControl(0);
      if (!running_ || g_stopSignal.load(std::memory_order_acquire)) break;

      if (paused_) {
        audio_.close();
        closeAudioDecoder();
        ::malloc_trim(0);
        while (paused_ && running_ &&
               !g_stopSignal.load(std::memory_order_acquire)) {
          pollControl(500);
        }
        resetClock();
        if (running_ && !g_stopSignal.load(std::memory_order_acquire) &&
            volume_ > 0.0) {
          ensureAudioReady();
        }
        continue;
      }

      if (eofReached) {
        // Non-looping playback finished: stay alive at 0% CPU holding final frame.
        pollControl(500);
        continue;
      }

      int ret = av_read_frame(fmt_, pkt);
      if (ret == AVERROR_EOF) {
        // Drain remaining frames from decoder
        avcodec_send_packet(vdec_, nullptr);
        while (avcodec_receive_frame(vdec_, frame) >= 0) {
          handleDecodedVideoFrame(frame);
          av_frame_unref(frame);
          if (!running_ || paused_ ||
              g_stopSignal.load(std::memory_order_acquire)) {
            break;
          }
        }
        if (!running_ || g_stopSignal.load(std::memory_order_acquire)) break;
        if (!opt_.loop) {
          eofReached = true;
          audio_.close();
          continue;
        }
        // Seamless loop back to start
        if (av_seek_frame(fmt_, vstreamIdx_, 0, AVSEEK_FLAG_BACKWARD) < 0) {
          avformat_seek_file(fmt_, -1, std::numeric_limits<int64_t>::min(), 0,
                             0, AVSEEK_FLAG_BACKWARD);
        }
        avcodec_flush_buffers(vdec_);
        if (adec_) avcodec_flush_buffers(adec_);
        audio_.flush();
        // Advance origin cleanly by one nominal frame past lastPtsSec so loop
        // wraps seamlessly without stalling or bursting.
        if (haveOrigin) {
          const double loopElapsed =
              (lastPtsSec - firstPtsSec + (1.0 / sourceFps_)) / opt_.speed;
          originTp += std::chrono::duration_cast<SteadyClock::duration>(
              std::chrono::duration<double>(std::max(0.0, loopElapsed)));
          firstPtsSec = 0.0;
          lastPtsSec = 0.0;
          nextAllowedPublishSec = 0.0;
        }
        decodedIndex = 0;
        continue;
      }
      if (ret < 0) {
        // Transient read error -> stop cleanly if we haven't produced anything
        if (!firstFrameProduced) {
          emitFatal("video stream read failed");
          av_frame_free(&audioFrame);
          av_frame_free(&swFrame);
          av_frame_free(&frame);
          av_packet_free(&pkt);
          return 2;
        }
        break;
      }

      if (pkt->stream_index == vstreamIdx_) {
        ret = avcodec_send_packet(vdec_, pkt);
        av_packet_unref(pkt);
        if (ret < 0) {
          // If hardware decoder rejected the stream before any frame appeared,
          // transparently fall back to software decoding.
          if (!firstFrameProduced && usingVaapi_) {
            std::fprintf(stderr,
                         "anispaper video-engine: vaapi decode failed on stream, "
                         "falling back to software decode\n");
            std::fflush(stderr);
            if (reopenSoftwareOnly()) {
              resetClock();
              continue;
            }
          }
          continue;
        }
        while (running_ && !paused_ &&
               !g_stopSignal.load(std::memory_order_acquire)) {
          ret = avcodec_receive_frame(vdec_, frame);
          if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
          if (ret < 0) {
            if (!firstFrameProduced && usingVaapi_) {
              av_frame_unref(frame);
              if (reopenSoftwareOnly()) {
                resetClock();
              }
            }
            break;
          }
          handleDecodedVideoFrame(frame);
          av_frame_unref(frame);
        }
      } else if (pkt->stream_index == astreamIdx_ && adec_ && audio_.isOpen() &&
                 volume_ > 0.0) {
        if (avcodec_send_packet(adec_, pkt) >= 0) {
          while (avcodec_receive_frame(adec_, audioFrame) >= 0) {
            decodeAndPushAudio(audioFrame, audioOutBuf);
            av_frame_unref(audioFrame);
          }
        }
        av_packet_unref(pkt);
      } else {
        av_packet_unref(pkt);
      }
    }

    if (benchRenderFramesEnabled()) {
      const double s =
          benchFrames > 0
              ? std::chrono::duration<double>(SteadyClock::now() - benchEpoch)
                    .count()
              : 0.0;
      std::fprintf(stderr,
                   "bench_render_frames phase=final frames=%llu elapsed_s=%.3f "
                   "fps=%.2f\n",
                   static_cast<unsigned long long>(benchFrames), s,
                   s > 0.0 ? static_cast<double>(benchFrames) / s : 0.0);
      std::fflush(stderr);
    }

    av_frame_free(&audioFrame);
    av_frame_free(&swFrame);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    cleanup();
    return 0;
  }

 private:
  bool openMedia(bool forceSoftware = false) {
    closeMedia();
    fmt_ = avformat_alloc_context();
    if (!fmt_) {
      lastError_ = "avformat_alloc_context failed";
      return false;
    }
    // Keep demuxer probing lean to minimize startup RAM and latency.
    fmt_->probesize = 1 * 1024 * 1024;
    fmt_->max_analyze_duration = 1000000;
    if (avformat_open_input(&fmt_, opt_.file.c_str(), nullptr, nullptr) < 0) {
      lastError_ = "unable to open video file";
      return false;
    }
    if (avformat_find_stream_info(fmt_, nullptr) < 0) {
      // Retry once with default probe size for unusual containers
      avformat_close_input(&fmt_);
      if (avformat_open_input(&fmt_, opt_.file.c_str(), nullptr, nullptr) < 0 ||
          avformat_find_stream_info(fmt_, nullptr) < 0) {
        lastError_ = "unable to read video stream info";
        return false;
      }
    }
    vstreamIdx_ =
        av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vstreamIdx_ < 0) {
      lastError_ = "file contains no video stream";
      return false;
    }
    vstream_ = fmt_->streams[vstreamIdx_];
    astreamIdx_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_AUDIO, -1,
                                      vstreamIdx_, nullptr, 0);
    rotationDeg_ = streamRotationDegrees(vstream_);

    const AVRational rate = av_guess_frame_rate(fmt_, vstream_, nullptr);
    if (rate.num > 0 && rate.den > 0) {
      const double f = av_q2d(rate);
      if (std::isfinite(f) && f >= 1.0 && f <= 240.0) sourceFps_ = f;
    }

    // Discard unused streams so demuxer doesn't buffer subtitle/attachment/
    // muted-audio packets in RAM.
    for (unsigned i = 0; i < fmt_->nb_streams; ++i) {
      if (static_cast<int>(i) == vstreamIdx_) continue;
      if (static_cast<int>(i) == astreamIdx_ && volume_ > 0.0) continue;
      fmt_->streams[i]->discard = AVDISCARD_ALL;
    }

    const AVCodec *codec = avcodec_find_decoder(vstream_->codecpar->codec_id);
    if (!codec) {
      lastError_ = "unsupported video codec";
      return false;
    }

    const char *hwEnv = std::getenv("ANISPAPER_VIDEO_HWDEC");
    const std::string hwPref = hwEnv ? std::string(hwEnv) : std::string();
    const bool allowVaapi =
        !forceSoftware && hwPref != "no" && hwPref != "sw" &&
        hwPref != "software";

#ifdef ANISPAPER_HAVE_VAAPI
    if (allowVaapi && tryOpenVaapi(codec)) {
      usingVaapi_ = true;
    } else
#else
    (void)allowVaapi;
#endif
    {
      if (!openSoftwareVideoDecoder(codec)) {
        lastError_ = "unable to initialize video decoder";
        return false;
      }
      usingVaapi_ = false;
    }

    if (volume_ > 0.0) {
      ensureAudioReady();
    }
    return true;
  }

#ifdef ANISPAPER_HAVE_VAAPI
  bool tryOpenVaapi(const AVCodec *codec) {
    // Verify the codec supports VAAPI hardware config before opening DRM node.
    bool codecHasVaapi = false;
    for (int i = 0;; ++i) {
      const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
      if (!cfg) break;
      if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
          cfg->device_type == AV_HWDEVICE_TYPE_VAAPI) {
        codecHasVaapi = true;
        break;
      }
    }
    if (!codecHasVaapi) return false;

    std::vector<std::string> candidates;
    if (const char *dev = std::getenv("ANISPAPER_DRM_DEVICE"); dev && *dev) {
      candidates.emplace_back(dev);
    } else {
      for (int idx = 128; idx < 136; ++idx) {
        std::string node = "/dev/dri/renderD" + std::to_string(idx);
        if (::access(node.c_str(), R_OK | W_OK) == 0) {
          candidates.push_back(std::move(node));
        }
      }
    }
    for (const std::string &node : candidates) {
      AVBufferRef *devRef = nullptr;
      if (av_hwdevice_ctx_create(&devRef, AV_HWDEVICE_TYPE_VAAPI, node.c_str(),
                                 nullptr, 0) < 0) {
        continue;
      }
      AVCodecContext *dec = avcodec_alloc_context3(codec);
      if (!dec) {
        av_buffer_unref(&devRef);
        continue;
      }
      if (avcodec_parameters_to_context(dec, vstream_->codecpar) < 0) {
        avcodec_free_context(&dec);
        av_buffer_unref(&devRef);
        continue;
      }
      dec->get_format = selectVaapiPixelFormat;
      dec->hw_device_ctx = av_buffer_ref(devRef);
      dec->extra_hw_frames = 2;
      if (avcodec_open2(dec, codec, nullptr) < 0) {
        avcodec_free_context(&dec);
        av_buffer_unref(&devRef);
        continue;
      }
      hwDeviceCtx_ = devRef;
      vdec_ = dec;
      drmNode_ = node;
      auto *hwCtx = reinterpret_cast<AVHWDeviceContext *>(hwDeviceCtx_->data);
      auto *vaCtx = reinterpret_cast<AVVAAPIDeviceContext *>(hwCtx->hwctx);
      if (vaCtx && vaCtx->display) {
        vpp_.init(vaCtx->display, opt_.width, opt_.height);
      }
      return true;
    }
    return false;
  }
#endif

  bool openSoftwareVideoDecoder(const AVCodec *codec) {
    vdec_ = avcodec_alloc_context3(codec);
    if (!vdec_) return false;
    if (avcodec_parameters_to_context(vdec_, vstream_->codecpar) < 0) {
      avcodec_free_context(&vdec_);
      return false;
    }
    const int64_t pixels =
        static_cast<int64_t>(vstream_->codecpar->width) *
        static_cast<int64_t>(vstream_->codecpar->height);
    // Tight thread cap keeps H.264/HEVC frame-thread DPB buffers compact:
    // 2 threads is plenty for <=1080p (~35 MiB PrivDirty), 3 for >1080p.
    vdec_->thread_count = (pixels > 1920LL * 1080LL) ? 3 : 2;
    vdec_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    if (avcodec_open2(vdec_, codec, nullptr) < 0) {
      avcodec_free_context(&vdec_);
      return false;
    }
    return true;
  }

  bool reopenSoftwareOnly() {
    return openMedia(true);
  }

  void ensureAudioReady() {
    if (astreamIdx_ < 0 || volume_ <= 0.0 || paused_) return;
    fmt_->streams[astreamIdx_]->discard = AVDISCARD_DEFAULT;
    audio_.setVolume(volume_);
    if (!adec_) {
      AVStream *ast = fmt_->streams[astreamIdx_];
      const AVCodec *acodec = avcodec_find_decoder(ast->codecpar->codec_id);
      if (!acodec) return;
      adec_ = avcodec_alloc_context3(acodec);
      if (!adec_) return;
      if (avcodec_parameters_to_context(adec_, ast->codecpar) < 0 ||
          avcodec_open2(adec_, acodec, nullptr) < 0) {
        avcodec_free_context(&adec_);
        return;
      }
      AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
      AVChannelLayout inLayout{};
      if (adec_->ch_layout.nb_channels > 0) {
        av_channel_layout_copy(&inLayout, &adec_->ch_layout);
      } else {
        av_channel_layout_default(&inLayout, 2);
      }
      const int effectiveInRate = std::max(
          8000,
          static_cast<int>(std::lround(
              (adec_->sample_rate > 0 ? adec_->sample_rate : 48000) * opt_.speed)));
      if (swr_alloc_set_opts2(&swr_, &outLayout, AV_SAMPLE_FMT_FLT,
                              static_cast<int>(LazyPulseAudio::kSampleRate),
                              &inLayout, adec_->sample_fmt, effectiveInRate,
                              0, nullptr) < 0 ||
          swr_init(swr_) < 0) {
        av_channel_layout_uninit(&inLayout);
        closeAudioDecoder();
        return;
      }
      av_channel_layout_uninit(&inLayout);
    }
    audio_.open();
  }

  void decodeAndPushAudio(const AVFrame *af, std::vector<float> &outBuf) {
    if (!swr_ || !audio_.isOpen()) return;
    const int dstSamples = static_cast<int>(av_rescale_rnd(
        swr_get_delay(swr_, adec_->sample_rate > 0 ? adec_->sample_rate : 48000) +
            af->nb_samples,
        LazyPulseAudio::kSampleRate,
        adec_->sample_rate > 0 ? adec_->sample_rate : 48000, AV_ROUND_UP));
    if (dstSamples <= 0) return;
    outBuf.resize(static_cast<size_t>(dstSamples) * LazyPulseAudio::kChannels);
    uint8_t *outPlanes[1] = {reinterpret_cast<uint8_t *>(outBuf.data())};
    const int produced =
        swr_convert(swr_, outPlanes, dstSamples,
                    const_cast<const uint8_t **>(af->extended_data),
                    af->nb_samples);
    if (produced > 0) {
      audio_.push(outBuf.data(),
                  static_cast<size_t>(produced) * LazyPulseAudio::kChannels);
    }
  }

  void closeAudioDecoder() {
    if (swr_) swr_free(&swr_);
    if (adec_) avcodec_free_context(&adec_);
    if (fmt_ && astreamIdx_ >= 0 &&
        static_cast<unsigned>(astreamIdx_) < fmt_->nb_streams) {
      fmt_->streams[astreamIdx_]->discard = AVDISCARD_ALL;
    }
  }

  void pollControl(int timeoutMs) {
    pollfd fds[2]{};
    nfds_t count = 0;
    int stdinSlot = -1;
    if (!stdinEof_) {
      stdinSlot = static_cast<int>(count);
      fds[count++] = {STDIN_FILENO, POLLIN, 0};
    }
    int sigSlot = -1;
    if (signalReadFd_ >= 0) {
      sigSlot = static_cast<int>(count);
      fds[count++] = {signalReadFd_, POLLIN, 0};
    }
    if (count == 0) {
      if (timeoutMs > 0) {
        ::poll(nullptr, 0, timeoutMs);
      }
      return;
    }
    const int rc = ::poll(fds, count, timeoutMs);
    if (rc <= 0) return;
    if (sigSlot >= 0 && (fds[sigSlot].revents & POLLIN)) {
      char buf[32];
      while (::read(signalReadFd_, buf, sizeof(buf)) > 0) {
      }
      running_ = false;
      return;
    }
    if (stdinSlot >= 0 && (fds[stdinSlot].revents & (POLLIN | POLLHUP | POLLERR))) {
      readStdinCommands();
    }
  }

  void readStdinCommands() {
    char buf[4096];
    while (true) {
      const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
      if (n > 0) {
        if (stdinBuf_.size() + static_cast<size_t>(n) > 65536) {
          stdinBuf_.clear();
        }
        stdinBuf_.append(buf, static_cast<size_t>(n));
        continue;
      }
      if (n == 0) {
        stdinEof_ = true;
      } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        stdinEof_ = true;
      }
      break;
    }
    while (true) {
      const size_t nl = stdinBuf_.find('\n');
      if (nl == std::string::npos) break;
      const std::string line = stdinBuf_.substr(0, nl);
      stdinBuf_.erase(0, nl + 1);
      handleCommandLine(line);
    }
  }

  void handleCommandLine(const std::string &line) {
    if (line.find("\"pause\"") != std::string::npos) {
      paused_ = true;
    } else if (line.find("\"resume\"") != std::string::npos) {
      paused_ = false;
    } else if (line.find("\"stop\"") != std::string::npos) {
      running_ = false;
    } else if (line.find("\"configure\"") != std::string::npos) {
      const double f = extractJsonNumber(line, "\"fps\"", -1.0);
      if (f >= 1.0) {
        fpsCap_ = std::clamp(static_cast<int>(std::lround(f)), 1, 60);
      }
      const double v = extractJsonNumber(line, "\"volume\"", -1.0);
      if (v >= 0.0) {
        volume_ = std::clamp(v, 0.0, 1.0);
        audio_.setVolume(volume_);
        if (volume_ <= 0.0) {
          audio_.close();
          closeAudioDecoder();
        } else if (!paused_) {
          ensureAudioReady();
        }
      }
    }
  }

  void logStartupDiagnostics() const {
    const char *backend = "ffmpeg-sw";
#ifdef ANISPAPER_HAVE_VAAPI
    if (usingVaapi_) {
      if (vpp_.mode() == VaVppPipeline::Mode::Rgba) backend = "ffmpeg-vaapi-vpp-rgba";
      else if (vpp_.mode() == VaVppPipeline::Mode::Nv12) backend = "ffmpeg-vaapi-vpp-nv12";
      else backend = "ffmpeg-vaapi-copy";
    }
#endif
    const char *scaleName = opt_.scaleMode == ScaleMode::Fit       ? "fit"
                            : opt_.scaleMode == ScaleMode::Stretch ? "stretch"
                                                                   : "cover";
    std::fprintf(
        stderr,
        "anispaper video-engine: backend=%s drm=%s src=%dx%d@%.2f dst=%dx%d "
        "scaling=%s fpsCap=%d speed=%.2f audio=%s\n",
        backend, drmNode_.empty() ? "none" : drmNode_.c_str(),
        vstream_->codecpar->width, vstream_->codecpar->height, sourceFps_,
        opt_.width, opt_.height, scaleName, fpsCap_, opt_.speed,
        (astreamIdx_ >= 0 && volume_ > 0.0) ? "on" : "off");
    std::fflush(stderr);
  }

  void closeMedia() {
    audio_.close();
    closeAudioDecoder();
    if (sws_) {
      sws_freeContext(sws_);
      sws_ = nullptr;
    }
#ifdef ANISPAPER_HAVE_VAAPI
    vpp_.destroy();
#endif
    if (vdec_) avcodec_free_context(&vdec_);
    if (hwDeviceCtx_) av_buffer_unref(&hwDeviceCtx_);
    if (fmt_) avformat_close_input(&fmt_);
    vstream_ = nullptr;
    vstreamIdx_ = -1;
    astreamIdx_ = -1;
    usingVaapi_ = false;
    drmNode_.clear();
  }

  void cleanup() {
    closeMedia();
    directBridge_.destroy();
    transport_.destroy();
  }

  Options opt_;
  int signalReadFd_ = -1;
  bool running_ = true;
  bool paused_ = false;
  bool stdinEof_ = false;
  std::string stdinBuf_;
  int fpsCap_ = 60;
  double volume_ = 0.0;
  double sourceFps_ = 30.0;
  int rotationDeg_ = 0;

  AVFormatContext *fmt_ = nullptr;
  AVStream *vstream_ = nullptr;
  int vstreamIdx_ = -1;
  int astreamIdx_ = -1;
  AVCodecContext *vdec_ = nullptr;
  AVCodecContext *adec_ = nullptr;
  AVBufferRef *hwDeviceCtx_ = nullptr;
  SwsContext *sws_ = nullptr;
  SwrContext *swr_ = nullptr;
  bool usingVaapi_ = false;
  std::string drmNode_;
#ifdef ANISPAPER_HAVE_VAAPI
  VaVppPipeline vpp_;
#endif
  LazyPulseAudio audio_;
  DirectBridgeWriter directBridge_;
  VideoTransport transport_;
  std::string lastError_;
};

}  // namespace

int main(int argc, char **argv) {
  // Keep glibc allocator lean: cap arenas to 2 and return large allocations
  // (>=128 KiB) straight to the OS via munmap instead of trapping them on the
  // heap.
  ::mallopt(M_ARENA_MAX, 2);
  ::mallopt(M_MMAP_THRESHOLD, 128 * 1024);
  ::mallopt(M_TRIM_THRESHOLD, 256 * 1024);

  // Quiet FFmpeg banner noise on stderr; fatal errors are emitted on stdout.
  av_log_set_level(AV_LOG_ERROR);

  if (const char *crash = std::getenv("ANISPAPER_TEST_CRASH_ON_START");
      crash && std::strcmp(crash, "1") == 0) {
    ::kill(::getpid(), SIGKILL);
  }

  Options opt;
  bool haveWidth = false;
  bool haveHeight = false;
  bool haveFps = false;
  bool haveVolume = false;
  bool haveSpeed = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--renderer-child") continue;
    if (arg == "--type" && i + 1 < argc) {
      ++i;  // always video
      continue;
    }
    if (arg == "--file" && i + 1 < argc) {
      opt.file = argv[++i];
    } else if (arg == "--preview" && i + 1 < argc) {
      ++i;
    } else if (arg == "--output" && i + 1 < argc) {
      ++i;
    } else if (arg == "--properties-file" && i + 1 < argc) {
      ++i;
    } else if (arg == "--width" && i + 1 < argc) {
      haveWidth = parseBoundedInt(argv[++i], 64, 3840, &opt.width);
      if (!haveWidth) { emitFatal("invalid renderer child arguments"); return 2; }
    } else if (arg == "--height" && i + 1 < argc) {
      haveHeight = parseBoundedInt(argv[++i], 64, 2160, &opt.height);
      if (!haveHeight) { emitFatal("invalid renderer child arguments"); return 2; }
    } else if (arg == "--fps" && i + 1 < argc) {
      haveFps = parseBoundedInt(argv[++i], 1, 60, &opt.fps);
      if (!haveFps) { emitFatal("invalid renderer child arguments"); return 2; }
    } else if (arg == "--volume" && i + 1 < argc) {
      haveVolume = parseBoundedDouble(argv[++i], 0.0, 1.0, &opt.volume);
      if (!haveVolume) { emitFatal("invalid renderer child arguments"); return 2; }
    } else if (arg == "--speed" && i + 1 < argc) {
      haveSpeed = parseBoundedDouble(argv[++i], 0.1, 4.0, &opt.speed);
      if (!haveSpeed) { emitFatal("invalid renderer child arguments"); return 2; }
    } else if (arg == "--loop" && i + 1 < argc) {
      opt.loop = std::string(argv[++i]) != "0";
    } else if (arg == "--scaling" && i + 1 < argc) {
      const std::string mode = argv[++i];
      if (mode == "fit") opt.scaleMode = ScaleMode::Fit;
      else if (mode == "stretch") opt.scaleMode = ScaleMode::Stretch;
      else opt.scaleMode = ScaleMode::Cover;
    } else if (arg == "--bridge-shm" && i + 1 < argc) {
      opt.bridgeShm = argv[++i];
    }
  }

  struct stat st{};
  if (opt.file.empty() || ::stat(opt.file.c_str(), &st) != 0 ||
      !S_ISREG(st.st_mode) || !haveWidth || !haveHeight) {
    emitFatal("invalid renderer child arguments");
    return 2;
  }
  if (!haveFps) opt.fps = 60;
  if (!haveVolume) opt.volume = 0.0;
  if (!haveSpeed) opt.speed = 1.0;

  // Non-blocking stdin + async-signal-safe shutdown pipe
  const int stdinFlags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  if (stdinFlags >= 0) {
    ::fcntl(STDIN_FILENO, F_SETFL, stdinFlags | O_NONBLOCK);
  }
  int sigPipe[2] = {-1, -1};
  if (::pipe2(sigPipe, O_CLOEXEC | O_NONBLOCK) == 0) {
    g_signalPipeWrite = sigPipe[1];
  }
  struct sigaction sa{};
  sa.sa_handler = handleTermSignal;
  sigemptyset(&sa.sa_mask);
  ::sigaction(SIGTERM, &sa, nullptr);
  ::sigaction(SIGINT, &sa, nullptr);
  ::signal(SIGPIPE, SIG_IGN);

  VideoEngine engine(std::move(opt), sigPipe[0]);
  const int rc = engine.run();

  g_signalPipeWrite = -1;
  if (sigPipe[0] >= 0) ::close(sigPipe[0]);
  if (sigPipe[1] >= 0) ::close(sigPipe[1]);
  return rc;
}
