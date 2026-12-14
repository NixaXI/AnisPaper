#!/usr/bin/env python3
"""Contract checks for runtime resource optimizations and System Monitor integration:
1. Lazy SDL audio device open in scene-engine (zero PipeWire/SDL threads while muted or paused).
2. Direct output-bridge SHM writes (--bridge-shm) avoiding the 16 MiB intermediate buffer.
3. Gaming Mode scene VRAM eviction after grace timer while preserving frozen bridge frame.
4. XDG systemd unit naming (app-org.anispaper.ui.service + Alias=anispaper.service).
"""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


# 1. Lazy SDL audio in scene-engine
sdl_h = read("third_party/linux-wallpaperengine/src/WallpaperEngine/Audio/Drivers/SDLAudioDriver.h")
sdl_cpp = read("third_party/linux-wallpaperengine/src/WallpaperEngine/Audio/Drivers/SDLAudioDriver.cpp")
app_cpp = read("third_party/linux-wallpaperengine/src/WallpaperEngine/Application/WallpaperApplication.cpp")

require("void syncDeviceState ()" in sdl_h and "void setPause (bool paused)" in sdl_h,
        "SDLAudioDriver missing lazy syncDeviceState / setPause declarations")
ctor_body = sdl_cpp.split("SDLAudioDriver::SDLAudioDriver", 1)[1].split("SDLAudioDriver::~SDLAudioDriver", 1)[0]
require("SDL_OpenAudioDevice" not in ctor_body and "SDL_InitSubSystem" not in ctor_body,
        "SDLAudioDriver constructor still opens SDL audio eagerly even when muted")
require("SDL_OpenAudioDevice" in sdl_cpp and "closeDevice" in sdl_cpp,
        "SDLAudioDriver missing lazy openDevice/closeDevice lifecycle")
require("m_audioDriver->setPause (true)" in app_cpp and "m_audioDriver->setPause (false)" in app_cpp,
        "WallpaperApplication does not mirror pause state to SDLAudioDriver")

# 2. Direct output bridge SHM (--bridge-shm)
bridge_cpp = read("src/bridge/frame_bridge.cpp")
isolated_cpp = read("src/renderers/isolated_renderer.cpp")
scene_cpp = read("src/scene_engine/main.cpp")
video_cpp = read("src/video_engine/main.cpp")

require("FrameBridge::syncFrameNo" in bridge_cpp,
        "FrameBridge missing syncFrameNo for direct child sequence tracking")
require('"--bridge-shm"' in isolated_cpp and 'setDirectBridgeTarget' in isolated_cpp,
        "IsolatedRenderer does not pass --bridge-shm for exact-size direct bridge writes")
require('arg == "--bridge-shm"' in scene_cpp and "sizeof (DirectBridgeHeader) == 32" in scene_cpp,
        "scene_engine missing --bridge-shm direct bridge writer or 32-byte ABI check")
require('arg == "--bridge-shm"' in video_cpp and "sizeof(DirectBridgeHeader) == 32" in video_cpp,
        "video_engine missing --bridge-shm direct bridge writer or 32-byte ABI check")

# 3. Gaming Mode scene VRAM eviction
manager_h = read("src/renderers/renderer_manager.h")
manager_cpp = read("src/renderers/renderer_manager.cpp")

require("bool gamingEvicted = false;" in manager_h and "evictSceneForGaming" in manager_h,
        "RendererManager header missing Gaming Mode scene eviction state")
require("ANISPAPER_SCENE_GAMING_EVICT_MS" in manager_cpp and "ANISPAPER_SCENE_EVICTED" in manager_cpp,
        "RendererManager missing configurable Gaming Mode scene eviction")
require("!entry->gamingEvicted && hasCurrentFrame" in manager_cpp,
        "RendererManager statusFor still marks intentionally evicted scenes as fallback")

# 4. System Monitor XDG app unit naming
cmake = read("CMakeLists.txt")
service_in = read("packaging/systemd/anispaper.service.in")

require("app-org.anispaper.ui.service" in cmake,
        "CMakeLists.txt does not install app-org.anispaper.ui.service")
require("Slice=app.slice" in service_in and "Alias=anispaper.service" in service_in,
        "anispaper.service.in missing Slice=app.slice or Alias=anispaper.service")

print("runtime_optimizations_contract: PASS")
