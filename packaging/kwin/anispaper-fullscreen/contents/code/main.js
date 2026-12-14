/*
    AnisPaper — per-output occlusion watcher for KWin (Plasma 6, Wayland).

    Why this lives inside the compositor: KWin does not expose
    zwlr_foreign_toplevel_management nor org_kde_plasma_window_management to
    ordinary clients, and the /KWin D-Bus object only offers queryWindowInfo,
    which is interactive (it waits for the user to click a window).  A KWin
    script is the only supported way for an external process to learn about
    window state on this compositor.

    Reports the NAMES OF THE OUTPUTS whose wallpaper is currently covered by:
      1. a fullscreen window on that output,
      2. a maximized window on that output (both axes), or
      3. one or more opaque normal windows (e.g. borderless / tiled panes)
         whose union covers >= 94% of the output's usable work area on the
         current virtual desktop and activity.

    Per-output on purpose: a maximized or fullscreen window on one monitor
    pauses only that monitor's renderer while the other screen keeps playing.

    Debug with:
      journalctl --user -b -f | grep -i anispaper-fullscreen
*/

function log(message) {
    if (typeof console !== "undefined" && console.info) {
        console.info("anispaper-fullscreen: " + message);
    }
}

const COVERAGE_THRESHOLD = 0.94;
const OPAQUE_THRESHOLD = 0.98;

const includeMaximized =
    typeof readConfig === "function" ? !!readConfig("IncludeMaximized", true) : true;
const includeCovered =
    typeof readConfig === "function" ? !!readConfig("IncludeCovered", true) : true;

let lastReported = "\u0000";  // sentinel: no report sent yet
const tracked = new Map();
let debounceTimer = null;

function outputNameOf(output) {
    if (!output || typeof output.name !== "string") return "";
    return output.name;
}

function windowOutputName(window) {
    return window ? outputNameOf(window.output) : "";
}

function isVisibleBlocker(window) {
    if (!window || window.deleted) return false;
    if (!window.normalWindow) return false;
    if (window.minimized || window.hidden || window.skipTaskbar) return false;
    if (typeof window.opacity === "number" && window.opacity < OPAQUE_THRESHOLD) return false;
    return true;
}

function onDesktop(window, currentDesktop) {
    if (window.onAllDesktops) return true;
    if (!currentDesktop) return true;
    const desktops = window.desktops;
    if (!desktops || desktops.length === 0) return true;
    const targetId = currentDesktop.id !== undefined ? currentDesktop.id : currentDesktop;
    for (let i = 0; i < desktops.length; i++) {
        const d = desktops[i];
        if (d === currentDesktop) return true;
        if (d && d.id !== undefined && d.id === targetId) return true;
    }
    return false;
}

function onActivity(window, currentActivity) {
    if (!currentActivity) return true;
    const activities = window.activities;
    if (!activities || activities.length === 0) return true;
    return activities.indexOf(currentActivity) >= 0;
}

function currentDesktopFor(screen) {
    if (typeof workspace.currentDesktopForScreen === "function" && screen) {
        try {
            const d = workspace.currentDesktopForScreen(screen);
            if (d) return d;
        } catch (e) {}
    }
    return workspace.currentDesktop || null;
}

function workAreaOf(screen, curDesk) {
    // MaximizeArea == 2 in KWin::clientAreaOption (usable desktop minus panels).
    if (typeof workspace.clientArea === "function" && screen) {
        try {
            const area = workspace.clientArea(2, screen, curDesk);
            if (area && area.width > 0 && area.height > 0) return area;
        } catch (e) {}
    }
    return screen && screen.geometry && screen.geometry.width > 0 && screen.geometry.height > 0
        ? screen.geometry
        : null;
}

function clampRectToArea(geo, area) {
    if (!geo || !area) return null;
    const x1 = Math.max(area.x, geo.x);
    const y1 = Math.max(area.y, geo.y);
    const x2 = Math.min(area.x + area.width, geo.x + geo.width);
    const y2 = Math.min(area.y + area.height, geo.y + geo.height);
    if (x2 - x1 <= 1 || y2 - y1 <= 1) return null;
    return { x1: x1, y1: y1, x2: x2, y2: y2 };
}

function unionCoverage(area, rects) {
    if (!area || area.width <= 0 || area.height <= 0 || rects.length === 0) return 0;
    const xs = [];
    const ys = [];
    for (let i = 0; i < rects.length; i++) {
        const r = rects[i];
        xs.push(r.x1, r.x2);
        ys.push(r.y1, r.y2);
    }
    xs.sort(function (a, b) { return a - b; });
    ys.sort(function (a, b) { return a - b; });

    const ux = [xs[0]];
    for (let i = 1; i < xs.length; i++) {
        if (xs[i] - ux[ux.length - 1] > 0.5) ux.push(xs[i]);
    }
    const uy = [ys[0]];
    for (let i = 1; i < ys.length; i++) {
        if (ys[i] - uy[uy.length - 1] > 0.5) uy.push(ys[i]);
    }

    let covered = 0;
    for (let ix = 0; ix < ux.length - 1; ix++) {
        const dx = ux[ix + 1] - ux[ix];
        const mx = ux[ix] + dx * 0.5;
        for (let iy = 0; iy < uy.length - 1; iy++) {
            const dy = uy[iy + 1] - uy[iy];
            const my = uy[iy] + dy * 0.5;
            for (let k = 0; k < rects.length; k++) {
                const r = rects[k];
                if (mx >= r.x1 && mx <= r.x2 && my >= r.y1 && my <= r.y2) {
                    covered += dx * dy;
                    break;
                }
            }
        }
    }
    return covered / (area.width * area.height);
}

function allScreens(windows) {
    if (workspace.screens && workspace.screens.length > 0) {
        return workspace.screens;
    }
    const fallback = [];
    const seen = {};
    for (let i = 0; i < windows.length; i++) {
        const out = windows[i] && windows[i].output;
        const name = outputNameOf(out);
        if (name && !seen[name]) {
            seen[name] = true;
            fallback.push(out);
        }
    }
    return fallback;
}

function coveredOutputs() {
    if (workspace.showingDesktop === true) return [];
    const windows = workspace.windowList ? workspace.windowList() : [];
    const screens = allScreens(windows);
    const curActivity = workspace.currentActivity || "";
    const names = [];

    for (let s = 0; s < screens.length; s++) {
        const screen = screens[s];
        const screenName = outputNameOf(screen);
        if (!screenName) continue;

        const curDesk = currentDesktopFor(screen);
        const area = workAreaOf(screen, curDesk);
        let isCovered = false;
        const rects = [];

        for (let i = 0; i < windows.length; i++) {
            const w = windows[i];
            if (!isVisibleBlocker(w)) continue;
            if (!onDesktop(w, curDesk)) continue;
            if (!onActivity(w, curActivity)) continue;

            const onThisOutput = w.output === screen || windowOutputName(w) === screenName;
            if (onThisOutput) {
                if (w.fullScreen) {
                    isCovered = true;
                    break;
                }
                // maximizeMode 3 == horizontally + vertically maximized.
                if (includeMaximized && w.maximizeMode === 3) {
                    isCovered = true;
                    break;
                }
            }

            if (includeCovered && area && w.frameGeometry) {
                const clipped = clampRectToArea(w.frameGeometry, area);
                if (clipped) rects.push(clipped);
            }
        }

        if (!isCovered && includeCovered && area && rects.length > 0) {
            if (unionCoverage(area, rects) >= COVERAGE_THRESHOLD) {
                isCovered = true;
            }
        }

        if (isCovered && names.indexOf(screenName) < 0) {
            names.push(screenName);
        }
    }

    names.sort();
    return names;
}

function report() {
    const names = coveredOutputs();
    // Compare as a joined string: the daemon only cares about the set, and this
    // keeps a repeated identical state from crossing D-Bus on every signal.
    const key = names.join(",");
    if (key === lastReported) return;
    lastReported = key;
    log("covered=[" + key + "]");
    // A failed call must never break the compositor script, so errors are
    // swallowed deliberately.
    // Pass a plain comma-separated string ("s") because KWin's QJSEngine
    // marshals JS arrays as QVariantList ("av") instead of QStringList ("as").
    try {
        callDBus("org.anispaper.Daemon", "/Gaming", "org.anispaper.Gaming",
                 "setCoveredOutputsCsv", key);
    } catch (error) {
        log("dbus call failed: " + error);
    }
}

function scheduleReport(delayMs) {
    if (!debounceTimer) {
        report();
        return;
    }
    const ms = typeof delayMs === "number" ? delayMs : 50;
    debounceTimer.interval = ms;
    debounceTimer.start();
}

function onStructuralChange() {
    scheduleReport(30);
}

function onGeometryChange() {
    scheduleReport(150);
}

function track(window) {
    if (!window || tracked.has(window)) return;
    if (!window.normalWindow) return;
    tracked.set(window, true);
    if (window.fullScreenChanged) window.fullScreenChanged.connect(onStructuralChange);
    if (window.maximizedChanged) window.maximizedChanged.connect(onStructuralChange);
    if (window.minimizedChanged) window.minimizedChanged.connect(onStructuralChange);
    if (window.hiddenChanged) window.hiddenChanged.connect(onStructuralChange);
    if (window.outputChanged) window.outputChanged.connect(onStructuralChange);
    if (window.desktopsChanged) window.desktopsChanged.connect(onStructuralChange);
    if (window.activitiesChanged) window.activitiesChanged.connect(onStructuralChange);
    if (window.frameGeometryChanged) window.frameGeometryChanged.connect(onGeometryChange);
    if (window.tileChanged) window.tileChanged.connect(onGeometryChange);
    if (window.opacityChanged) window.opacityChanged.connect(onGeometryChange);
    if (window.closed) {
        window.closed.connect(function () {
            tracked.delete(window);
            onStructuralChange();
        });
    }
}

function main() {
    if (typeof QTimer === "function") {
        try {
            debounceTimer = new QTimer();
            debounceTimer.singleShot = true;
            debounceTimer.interval = 50;
            debounceTimer.timeout.connect(report);
        } catch (e) {
            debounceTimer = null;
        }
    }
    workspace.windowList().forEach(track);
    workspace.windowAdded.connect(function (window) {
        track(window);
        onStructuralChange();
    });
    workspace.windowRemoved.connect(onStructuralChange);
    if (workspace.screensChanged) workspace.screensChanged.connect(onStructuralChange);
    if (workspace.currentDesktopChanged) workspace.currentDesktopChanged.connect(onStructuralChange);
    if (workspace.currentActivityChanged) workspace.currentActivityChanged.connect(onStructuralChange);
    if (workspace.showingDesktopChanged) workspace.showingDesktopChanged.connect(onStructuralChange);
    log("loaded (includeMaximized=" + includeMaximized + ", includeCovered=" + includeCovered + ")");
    report();
}

if (typeof workspace !== "undefined") {
    main();
}

if (typeof module !== "undefined" && module.exports) {
    module.exports = {
        coveredOutputs: coveredOutputs,
        unionCoverage: unionCoverage,
        isVisibleBlocker: isVisibleBlocker,
        report: report,
        resetLastReported: function () { lastReported = "\u0000"; },
    };
}
