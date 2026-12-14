#!/usr/bin/env python3
"""Contract checks preventing scene off-center shift, stretch, and zoom regressions."""

from __future__ import annotations

import pathlib
import sys


def require(text: str, needle: str, label: str) -> None:
    if needle not in text:
        raise AssertionError(f"missing expected invariant ({label}): {needle!r}")


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[1]

    mouse_cpp = (
        root
        / "third_party/linux-wallpaperengine/src/WallpaperEngine/Input/Drivers/GLFWMouseInput.cpp"
    ).read_text(encoding="utf-8")
    require(mouse_cpp, "settings.render.offscreen", "offscreen centered mouse guard")
    require(mouse_cpp, "* 0.5", "viewport center calculation in offscreen mode")

    cimage_cpp = (
        root
        / "third_party/linux-wallpaperengine/src/WallpaperEngine/Render/Objects/CImage.cpp"
    ).read_text(encoding="utf-8")
    require(
        cimage_cpp,
        "camera.parallax.enabled->value->getBool ()",
        "boolean parallax check instead of unique_ptr truthiness",
    )
    require(
        cimage_cpp,
        "getUnzoomedProjection ()",
        "screen-space overlays stay aligned when scene zoom != 1",
    )

    parser_cpp = (
        root
        / "third_party/linux-wallpaperengine/src/WallpaperEngine/Data/Parsers/WallpaperParser.cpp"
    ).read_text(encoding="utf-8")
    require(parser_cpp, 'general.user ("zoom"', "scene general.zoom parsed")

    camera_cpp = (
        root
        / "third_party/linux-wallpaperengine/src/WallpaperEngine/Render/Camera.cpp"
    ).read_text(encoding="utf-8")
    require(camera_cpp, "getZoom ()", "orthographic projection honors general.zoom")

    cpass_cpp = (
        root
        / "third_party/linux-wallpaperengine/src/WallpaperEngine/Render/Objects/Effects/CPass.cpp"
    ).read_text(encoding="utf-8")
    require(
        cpass_cpp,
        "resolved != nullptr && resolved->getResolution () != nullptr",
        "CPass::setupTextureUniforms guards null particle/pass textures against SIGSEGV",
    )

    scene_main = (root / "src/scene_engine/main.cpp").read_text(encoding="utf-8")
    require(scene_main, '"--disable-parallax"', "offscreen scene child disables parallax drift")
    require(scene_main, "clearLetterbox", "fit-mode letterbox destination clearing")
    require(scene_main, "firstFramePublished", "startup-while-paused emits real first frame")

    print("scene_framing_contract: PASS")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as exc:
        print(f"scene_framing_contract: FAIL: {exc}", file=sys.stderr)
        raise SystemExit(1)
