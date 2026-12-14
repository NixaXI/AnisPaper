#!/usr/bin/env python3
"""Regression tests for per-output window occlusion pausing (KWin script + daemon + UI)."""

from __future__ import annotations

import pathlib
import shutil
import subprocess
import sys


ROOT = pathlib.Path(__file__).resolve().parents[1]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def run_kwin_js_tests() -> None:
    node = shutil.which("node")
    require(node is not None, "node is required to execute KWin occlusion script unit tests")
    script_path = ROOT / "packaging/kwin/anispaper-fullscreen/contents/code/main.js"
    harness = r"""
const assert = require("assert");
const scriptPath = process.argv[1];

const dp1 = { name: "DP-1", geometry: { x: 0, y: 0, width: 1600, height: 900 } };
const hdmi = { name: "HDMI-A-1", geometry: { x: 1600, y: 0, width: 1600, height: 900 } };
const desk1 = { id: "desk-1" };
const desk2 = { id: "desk-2" };

const dbusCalls = [];
let windows = [];

function makeSignal() {
  const listeners = [];
  return {
    connect(fn) { listeners.push(fn); },
    emit(...args) { for (const fn of listeners) fn(...args); },
  };
}

global.readConfig = (_key, def) => def;
global.callDBus = (svc, path, iface, method, arg) => {
  dbusCalls.push({ svc, path, iface, method, arg });
};
global.QTimer = function () {
  this.interval = 0;
  this.singleShot = false;
  this.timeout = makeSignal();
  this.start = () => { this.timeout.emit(); };
};
global.workspace = {
  screens: [dp1, hdmi],
  currentDesktop: desk1,
  currentActivity: "act-1",
  showingDesktop: false,
  currentDesktopForScreen: () => global.workspace.currentDesktop,
  clientArea: (_opt, screen) => ({
    x: screen.geometry.x,
    y: screen.geometry.y,
    width: screen.geometry.width,
    height: screen.geometry.height - 40,
  }),
  windowList: () => windows,
  windowAdded: makeSignal(),
  windowRemoved: makeSignal(),
  screensChanged: makeSignal(),
  currentDesktopChanged: makeSignal(),
  currentActivityChanged: makeSignal(),
  showingDesktopChanged: makeSignal(),
};

function makeWin(overrides) {
  return Object.assign({
    normalWindow: true,
    deleted: false,
    minimized: false,
    hidden: false,
    skipTaskbar: false,
    fullScreen: false,
    maximizeMode: 0,
    opacity: 1.0,
    onAllDesktops: false,
    desktops: [desk1],
    activities: ["act-1"],
    output: dp1,
    frameGeometry: { x: 100, y: 100, width: 600, height: 400 },
  }, overrides || {});
}

const mod = require(scriptPath);
assert.deepStrictEqual(mod.coveredOutputs(), [], "empty desktop must not pause");
assert.strictEqual(dbusCalls.length, 1, "initial empty report sent once");
assert.strictEqual(dbusCalls[0].method, "setCoveredOutputsCsv");
assert.strictEqual(dbusCalls[0].arg, "");

// 1. Fullscreen on HDMI-A-1 pauses only HDMI-A-1.
windows = [makeWin({ output: hdmi, fullScreen: true, frameGeometry: hdmi.geometry })];
assert.deepStrictEqual(mod.coveredOutputs(), ["HDMI-A-1"]);

// 2. Maximized on DP-1 pauses only DP-1.
windows = [makeWin({ output: dp1, maximizeMode: 3, frameGeometry: { x: 0, y: 0, width: 1600, height: 856 } })];
assert.deepStrictEqual(mod.coveredOutputs(), ["DP-1"]);

// 3. Minimized or hidden maximized window does NOT pause.
windows = [
  makeWin({ output: dp1, maximizeMode: 3, minimized: true }),
  makeWin({ output: hdmi, maximizeMode: 3, hidden: true }),
];
assert.deepStrictEqual(mod.coveredOutputs(), []);

// 4. Semi-transparent maximized window does NOT pause.
windows = [makeWin({ output: dp1, maximizeMode: 3, opacity: 0.85, frameGeometry: { x: 0, y: 0, width: 1600, height: 860 } })];
assert.deepStrictEqual(mod.coveredOutputs(), []);

// 5. Maximized window on another virtual desktop or activity does NOT pause.
windows = [
  makeWin({ output: dp1, maximizeMode: 3, desktops: [desk2] }),
  makeWin({ output: hdmi, maximizeMode: 3, activities: ["act-other"] }),
];
assert.deepStrictEqual(mod.coveredOutputs(), []);

// 6. Floating half-screen or 85% window does NOT pause.
windows = [
  makeWin({ output: dp1, frameGeometry: { x: 0, y: 0, width: 800, height: 860 } }),
  makeWin({ output: hdmi, frameGeometry: { x: 1660, y: 30, width: 1480, height: 790 } }),
];
assert.deepStrictEqual(mod.coveredOutputs(), []);

// 7. Borderless full-size window (maximizeMode=0, fullScreen=false) DOES pause.
windows = [makeWin({ output: dp1, frameGeometry: { x: 0, y: 0, width: 1600, height: 856 } })];
assert.deepStrictEqual(mod.coveredOutputs(), ["DP-1"]);

// 8. Two side-by-side tiled windows with 8px gaps DO pause HDMI-A-1 only.
windows = [
  makeWin({ output: hdmi, frameGeometry: { x: 1608, y: 8, width: 788, height: 844 } }),
  makeWin({ output: hdmi, frameGeometry: { x: 2404, y: 8, width: 788, height: 844 } }),
];
assert.deepStrictEqual(mod.coveredOutputs(), ["HDMI-A-1"]);

// 9. Four quadrant tiled windows with 8px gaps DO pause DP-1.
windows = [
  makeWin({ output: dp1, frameGeometry: { x: 8, y: 8, width: 788, height: 418 } }),
  makeWin({ output: dp1, frameGeometry: { x: 804, y: 8, width: 788, height: 418 } }),
  makeWin({ output: dp1, frameGeometry: { x: 8, y: 434, width: 788, height: 418 } }),
  makeWin({ output: dp1, frameGeometry: { x: 804, y: 434, width: 788, height: 418 } }),
];
assert.deepStrictEqual(mod.coveredOutputs(), ["DP-1"]);

// 10. Show desktop clears occlusion even when maximized windows exist.
windows = [makeWin({ output: dp1, maximizeMode: 3 })];
global.workspace.showingDesktop = true;
assert.deepStrictEqual(mod.coveredOutputs(), []);
global.workspace.showingDesktop = false;

// 11. Deduplication in report(): repeated state skips redundant D-Bus calls,
//     moving maximized window to HDMI-A-1 sends updated report.
mod.report();
const countAfterDp1 = dbusCalls.length;
assert.strictEqual(dbusCalls[dbusCalls.length - 1].arg, "DP-1");
mod.report();
assert.strictEqual(dbusCalls.length, countAfterDp1, "duplicate state must not spam D-Bus");
windows = [makeWin({ output: hdmi, maximizeMode: 3, frameGeometry: { x: 1600, y: 0, width: 1600, height: 860 } })];
mod.report();
assert.strictEqual(dbusCalls.length, countAfterDp1 + 1);
assert.strictEqual(dbusCalls[dbusCalls.length - 1].arg, "HDMI-A-1");

console.log("kwin_occlusion_js: PASS");
"""
    res = subprocess.run([node, "-e", harness, str(script_path)], text=True, capture_output=True)
    if res.returncode != 0:
        raise AssertionError(f"KWin JS harness failed:\n{res.stdout}\n{res.stderr}")


def check_contracts() -> None:
    daemon = (ROOT / "src/daemon/main.cpp").read_text(encoding="utf-8")
    manager_h = (ROOT / "src/renderers/renderer_manager.h").read_text(encoding="utf-8")
    manager = (ROOT / "src/renderers/renderer_manager.cpp").read_text(encoding="utf-8")
    rpc_h = (ROOT / "src/ui/rpc_client.h").read_text(encoding="utf-8")
    rpc_cpp = (ROOT / "src/ui/rpc_client.cpp").read_text(encoding="utf-8")
    bridge = (ROOT / "src/ui/web/bridge.js").read_text(encoding="utf-8")
    index = (ROOT / "src/ui/web/index.html").read_text(encoding="utf-8")
    kwin_js = (ROOT / "packaging/kwin/anispaper-fullscreen/contents/code/main.js").read_text(encoding="utf-8")

    # Never reintroduce interactive KWin crosshair picker in executable code.
    code_lines = lambda text: "\n".join(
        line for line in text.splitlines() if not line.lstrip().startswith("//")
    )
    require("queryWindowInfo" not in code_lines(daemon), "daemon must never call KWin queryWindowInfo")
    require("queryWindowInfo" not in code_lines(manager), "renderer manager must never call KWin queryWindowInfo")
    # Daemon owns pauseOnCover setting + Wayland KWin auto-load guarded by D-Bus ownership.
    require("pauseOnCover" in daemon, "daemon missing pauseOnCover setting")
    require("gamingBusOwned_" in daemon, "KWin sync must be gated by D-Bus ownership")
    require("syncKwinOcclusionScript" in daemon, "daemon missing KWin script sync")
    require("setCoveredOutputsCsv" in daemon, "daemon missing D-Bus string slot for KWin callDBus")
    require("/Scripting/Script%1" in daemon, "daemon must invoke KWin Script.run() after loadScript")
    require("unloadKwinOcclusionScript" in daemon, "daemon missing KWin script unload on shutdown/disable")
    require("setPauseOnCover" in manager_h and "setPauseOnCover" in manager,
            "RendererManager missing setPauseOnCover")
    require("pauseReason" in manager, "RendererManager status missing pauseReason")
    # UI exposes toggle end to end.
    require("pauseOnCover" in rpc_h and "setPauseOnCover" in rpc_cpp,
            "RpcClient missing pauseOnCover plumbing")
    require("anisOnCover" in bridge and "paintCoverPref" in bridge,
            "bridge.js missing pauseOnCover wiring")
    require('id="knobCover"' in index and "paintCoverPref" in index,
            "index.html missing pause-covered toggle")
    # KWin script uses QTimer (KWin 6 has no setTimeout).
    require("new QTimer()" in kwin_js and "setTimeout" not in kwin_js,
            "KWin script must use QTimer, not setTimeout")


def main() -> int:
    run_kwin_js_tests()
    check_contracts()
    print("occlusion_pause_test: PASS")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as exc:
        print(f"occlusion_pause_test: FAIL: {exc}", file=sys.stderr)
        raise SystemExit(1)
