#!/usr/bin/env python3
"""Regression checks for anis-paper-video-engine memory, scaling, pause, and cleanup."""

import base64
import json
import mmap
import os
import pathlib
import select
import struct
import subprocess
import sys
import tempfile
import time


DAEMON = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) >= 2 else None
VIDEO_ENGINE = pathlib.Path(sys.argv[2]).resolve() if len(sys.argv) >= 3 else None


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def smaps_pss_kb(pid):
    for line in pathlib.Path(f"/proc/{pid}/smaps_rollup").read_text().splitlines():
        if line.startswith("Pss:"):
            return int(line.split()[1])
    return 0


def read_event(proc, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ready, _, _ = select.select([proc.stdout], [], [], 0.2)
        if not ready:
            if proc.poll() is not None:
                return None
            continue
        line = proc.stdout.readline()
        if not line:
            return None
        return json.loads(line)
    return None


def wait_for_frame(proc, timeout=10.0):
    transport = None
    ready = False
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ev = read_event(proc, timeout=max(0.1, deadline - time.monotonic()))
        if ev is None:
            break
        kind = ev.get("event")
        if kind == "fatal":
            raise AssertionError(f"worker fatal: {ev}")
        if kind == "transport":
            transport = ev
        elif kind == "ready":
            ready = True
        elif kind == "frame":
            return transport, ready, ev
    raise AssertionError("timeout waiting for frame event")


def read_shm_pixel(transport, seq, x, y):
    path = f"/dev/shm{transport['path']}"
    w = int(transport["width"])
    h = int(transport["height"])
    stride = int(transport["stride"])
    buffers = int(transport["buffers"])
    slot_bytes = stride * h
    fd = os.open(path, os.O_RDONLY)
    try:
        m = mmap.mmap(fd, 64 + slot_bytes * buffers, prot=mmap.PROT_READ)
        try:
            require(m[0:4] == b"ANST", "bad SHM magic")
            frame_no = struct.unpack_from("<Q", m, 8)[0]
            require(frame_no >= seq, f"frame_no {frame_no} < seq {seq}")
            idx = seq % buffers
            off = 64 + idx * slot_bytes + y * stride + x * 4
            return tuple(m[off:off + 4])
        finally:
            m.close()
    finally:
        os.close(fd)


def stop_proc(proc):
    if proc.poll() is None:
        try:
            proc.stdin.write('{"command":"stop"}\n')
            proc.stdin.flush()
            proc.wait(timeout=4)
        except Exception:
            proc.kill()
            proc.wait(timeout=4)


def check_daemon_linkage():
    out = subprocess.run(["ldd", str(DAEMON)], capture_output=True, text=True, check=True).stdout
    require("libQt6WebEngineCore" not in out, "anis-paperd still links Qt6WebEngineCore")
    require("libmpv" not in out, "anis-paperd still links libmpv")
    vout = subprocess.run(["ldd", str(VIDEO_ENGINE)], capture_output=True, text=True, check=True).stdout
    require("libQt6" not in vout, "anis-paper-video-engine must not link Qt6")
    require("libmpv" not in vout, "anis-paper-video-engine must not link libmpv")
    require("libQt6WebEngineCore" not in vout, "anis-paper-video-engine must not link WebEngine")


def make_clip(path, size, duration=2):
    subprocess.run(
        [
            "ffmpeg", "-y", "-v", "error", "-f", "lavfi",
            "-i", f"testsrc2=size={size}:rate=30",
            "-t", str(duration), "-pix_fmt", "yuv420p", "-c:v", "libx264", str(path),
        ],
        check=True,
    )


def main():
    require(DAEMON and DAEMON.is_file() and VIDEO_ENGINE and VIDEO_ENGINE.is_file(),
            "usage: video_engine_memory_test.py <anis-paperd> <anis-paper-video-engine>")
    check_daemon_linkage()

    with tempfile.TemporaryDirectory(prefix="anispaper-video-mem-") as td:
        root = pathlib.Path(td)
        clip1080 = root / "clip1080.mp4"
        portrait = root / "portrait.mp4"
        make_clip(clip1080, "1920x1080", duration=2)
        make_clip(portrait, "180x320", duration=2)

        # 1) Dual-monitor 1080p concurrent workers: verify low PSS, double-buffer
        #    SHM, pause/resume, live configure, and clean SHM removal.
        procs = []
        transports = []
        try:
            for idx in range(2):
                p = subprocess.Popen(
                    [
                        str(VIDEO_ENGINE), "--file", str(clip1080),
                        "--width", "1920", "--height", "1080", "--fps", "30",
                        "--volume", "0", "--speed", "1.0", "--loop", "1",
                        "--scaling", "cover",
                    ],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                    text=True,
                )
                procs.append(p)
            for p in procs:
                tr, rdy, ev = wait_for_frame(p)
                require(rdy, "video engine never emitted ready")
                require(tr is not None and tr["buffers"] == 2,
                        f"expected 2 SHM buffers, got {tr}")
                require(ev.get("shm") is True and ev.get("fallback") is False,
                        f"unexpected frame event: {ev}")
                transports.append(tr)

            # Let both workers run briefly to settle RSS/PSS
            time.sleep(1.5)
            pss_sum_mib = sum(smaps_pss_kb(p.pid) for p in procs) / 1024.0
            require(pss_sum_mib < 300.0,
                    f"2x 1080p video workers PSS too high: {pss_sum_mib:.1f} MiB (budget < 300 MiB)")

            # Verify pause freezes frame emission and resume restarts it
            p0 = procs[0]
            p0.stdin.write('{"command":"pause"}\n')
            p0.stdin.flush()
            time.sleep(0.3)
            # Drain buffered stdout lines
            while select.select([p0.stdout], [], [], 0.05)[0]:
                p0.stdout.readline()
            # Ensure no new frames arrive while paused
            got_while_paused = select.select([p0.stdout], [], [], 0.35)[0]
            require(not got_while_paused, "video engine emitted frames while paused")

            p0.stdin.write('{"command":"configure","fps":20,"volume":0.0}\n{"command":"resume"}\n')
            p0.stdin.flush()
            resumed = read_event(p0, timeout=3.0)
            require(resumed is not None and resumed.get("event") == "frame",
                    f"video engine did not resume after pause: {resumed}")
        finally:
            for p in procs:
                stop_proc(p)

        for tr in transports:
            require(not os.path.exists(f"/dev/shm{tr['path']}"),
                    f"leaked SHM object after stop: {tr['path']}")

        # 2) Fit mode letterbox check on portrait clip (180x320 -> 320x180)
        #    Leftmost pixel (2, 90) must be #0A0D14 letterbox background.
        for hwdec in ("auto", "no"):
            env = os.environ.copy()
            env["ANISPAPER_VIDEO_HWDEC"] = hwdec
            p = subprocess.Popen(
                [
                    str(VIDEO_ENGINE), "--file", str(portrait),
                    "--width", "320", "--height", "180", "--fps", "30",
                    "--volume", "0", "--speed", "1.0", "--loop", "1",
                    "--scaling", "fit",
                ],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                text=True, env=env,
            )
            try:
                tr, _, ev = wait_for_frame(p)
                px = read_shm_pixel(tr, ev["seq"], 2, 90)
                require(abs(px[0] - 0x0A) <= 4 and abs(px[1] - 0x0D) <= 4 and abs(px[2] - 0x14) <= 4,
                        f"fit mode ({hwdec}) did not letterbox with #0A0D14: got {px}")
            finally:
                stop_proc(p)

        # 3) Legacy JPEG fallback path when ANISPAPER_CHILD_SHM_TRANSPORT=0
        env = os.environ.copy()
        env["ANISPAPER_CHILD_SHM_TRANSPORT"] = "0"
        env["ANISPAPER_VIDEO_HWDEC"] = "no"
        p = subprocess.Popen(
            [
                str(VIDEO_ENGINE), "--file", str(portrait),
                "--width", "320", "--height", "180", "--fps", "30",
                "--volume", "0", "--speed", "1.0", "--loop", "0",
                "--scaling", "cover",
            ],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, env=env,
        )
        try:
            tr, rdy, ev = wait_for_frame(p)
            require(rdy and tr is None and "jpeg" in ev, f"expected JPEG fallback, got {ev}")
            raw = base64.b64decode(ev["jpeg"], validate=True)
            require(raw.startswith(b"\xff\xd8") and raw.endswith(b"\xff\xd9"),
                    "JPEG fallback did not emit valid JPEG")
        finally:
            stop_proc(p)

        print(f"video_engine_memory_test: PASS (2x 1080p combined PSS={pss_sum_mib:.1f} MiB)")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"video_engine_memory_test: FAIL {exc}", file=sys.stderr)
        sys.exit(1)
