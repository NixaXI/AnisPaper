#!/usr/bin/env python3
"""Queue a Wallpaper Engine workshop item in the running Steam client's download manager."""
from __future__ import annotations

import argparse
import ctypes
import os
import signal
import struct
import sys
import time
from ctypes import (
    CFUNCTYPE,
    POINTER,
    byref,
    c_bool,
    c_char_p,
    c_int,
    c_uint32,
    c_uint64,
    c_void_p,
    create_string_buffer,
    sizeof,
)

APP_ID = "431960"
SUBSCRIBED = 1
INSTALLED = 4
NEEDS_UPDATE = 8
DOWNLOADING = 16
PENDING = 32

# Frozen versioned Steamworks SDK ABI (Linux x86_64 Itanium C++ ABI, no virtual
# destructor, no #if guards in ISteamClient/ISteamUGC):
# - isteamclient.h: STEAMCLIENT_INTERFACE_VERSION = "SteamClient021"
#   (includes STEAM_PRIVATE_API virtual slots, so GetISteamUGC is 26)
# - isteamugc.h:    STEAMUGC_INTERFACE_VERSION    = "STEAMUGC_INTERFACE_VERSION020"
# - RemoteStorageSubscribePublishedFileResult_t callback_id = 1313 (pack 4 on Linux)
STEAM_CLIENT_VERSION = b"SteamClient021"
STEAM_UGC_VERSION = b"STEAMUGC_INTERFACE_VERSION020"
VTABLE_CLIENT_GET_ISTEAMUGC = 26
VTABLE_UGC_SUBSCRIBE_ITEM = 72
VTABLE_UGC_GET_NUM_SUBSCRIBED = 74
VTABLE_UGC_GET_ITEM_STATE = 76
VTABLE_UGC_GET_DOWNLOAD_INFO = 78
VTABLE_UGC_DOWNLOAD_ITEM = 79
CALLBACK_SUBSCRIBE_RESULT = 1313
SUBSCRIBE_RESULT_FMT = "<iQ"


class HelperError(Exception):
    def __init__(self, code: int, message: str) -> None:
        super().__init__(message)
        self.code = code
        self.message = message


def _vfn(obj_ptr: int, index: int, restype, *argtypes):
    vtable = ctypes.cast(obj_ptr, POINTER(POINTER(c_void_p)))[0]
    fn_addr = vtable[index]
    if not fn_addr:
        raise HelperError(4, "FAIL null_vtable_entry")
    return CFUNCTYPE(restype, c_void_p, *argtypes)(fn_addr)


def steam_roots() -> list[str]:
    override = os.environ.get("ANISPAPER_STEAM_ROOT", "").strip()
    if override:
        return [os.path.expanduser(override)]
    home = os.path.expanduser("~")
    out: list[str] = []
    for path in (
        os.path.join(home, ".local/share/Steam"),
        os.path.join(home, ".steam/steam"),
    ):
        real = os.path.realpath(path) if os.path.exists(path) else path
        if os.path.isdir(path) and real not in out:
            out.append(real)
    return out


class SteamApiBackend:
    """Flat C API backend when Valve's libsteam_api.so is available."""

    def __init__(self, api_path: str, client_dir: str | None) -> None:
        if client_dir:
            os.environ["LD_LIBRARY_PATH"] = client_dir + ":" + os.environ.get("LD_LIBRARY_PATH", "")
            client_so = os.path.join(client_dir, "steamclient.so")
            if os.path.isfile(client_so):
                ctypes.CDLL(client_so, mode=ctypes.RTLD_GLOBAL)
        self._api = ctypes.CDLL(api_path)
        self._initialized = False
        self._api.SteamAPI_IsSteamRunning.restype = c_bool
        if not self._api.SteamAPI_IsSteamRunning():
            raise HelperError(2, "FAIL not_running")

        err = create_string_buffer(1024)
        self._api.SteamAPI_InitFlat.argtypes = [c_char_p]
        self._api.SteamAPI_InitFlat.restype = c_int
        rc = self._api.SteamAPI_InitFlat(err)
        if rc != 0:
            raise HelperError(3, f"FAIL init {rc} {err.value[:120]!r}")
        self._initialized = True

        self._ugc = None
        for sym in ("SteamAPI_SteamUGC_v021", "SteamAPI_SteamUGC_v020", "SteamAPI_SteamUGC_v018"):
            fn = getattr(self._api, sym, None)
            if fn is not None:
                fn.restype = c_void_p
                self._ugc = fn()
                if self._ugc:
                    break
        if not self._ugc:
            self.close()
            raise HelperError(4, "FAIL no_ugc")

        self._api.SteamAPI_ISteamUGC_SubscribeItem.argtypes = [c_void_p, c_uint64]
        self._api.SteamAPI_ISteamUGC_SubscribeItem.restype = c_uint64
        self._api.SteamAPI_ISteamUGC_DownloadItem.argtypes = [c_void_p, c_uint64, c_bool]
        self._api.SteamAPI_ISteamUGC_DownloadItem.restype = c_bool
        self._api.SteamAPI_ISteamUGC_GetItemState.argtypes = [c_void_p, c_uint64]
        self._api.SteamAPI_ISteamUGC_GetItemState.restype = c_uint32
        self._api.SteamAPI_ISteamUGC_GetNumSubscribedItems.argtypes = [c_void_p]
        self._api.SteamAPI_ISteamUGC_GetNumSubscribedItems.restype = c_uint32
        self._api.SteamAPI_ISteamUGC_GetItemDownloadInfo.argtypes = [
            c_void_p,
            c_uint64,
            POINTER(c_uint64),
            POINTER(c_uint64),
        ]
        self._api.SteamAPI_ISteamUGC_GetItemDownloadInfo.restype = c_bool
        self._api.SteamAPI_RunCallbacks.restype = None

    def subscribe(self, pub_id: int) -> int:
        return int(self._api.SteamAPI_ISteamUGC_SubscribeItem(self._ugc, c_uint64(pub_id)))

    def download(self, pub_id: int) -> bool:
        return bool(self._api.SteamAPI_ISteamUGC_DownloadItem(self._ugc, c_uint64(pub_id), True))

    def item_state(self, pub_id: int) -> int:
        return int(self._api.SteamAPI_ISteamUGC_GetItemState(self._ugc, c_uint64(pub_id)))

    def num_subscribed(self) -> int:
        return int(self._api.SteamAPI_ISteamUGC_GetNumSubscribedItems(self._ugc))

    def download_info(self, pub_id: int) -> tuple[int, int]:
        downloaded = c_uint64(0)
        total = c_uint64(0)
        self._api.SteamAPI_ISteamUGC_GetItemDownloadInfo(
            self._ugc, c_uint64(pub_id), byref(downloaded), byref(total)
        )
        return downloaded.value, total.value

    def subscribe_result(self, call_handle: int, pub_id: int) -> int | None:
        return None

    def pump(self) -> None:
        self._api.SteamAPI_RunCallbacks()

    def close(self) -> None:
        if self._initialized:
            self._initialized = False
            shutdown = getattr(self._api, "SteamAPI_Shutdown", None)
            if shutdown is not None:
                shutdown()


class SteamClientBackend:
    """Direct IPC backend via the Steam client's own steamclient.so."""

    def __init__(self, client_path: str) -> None:
        if sys.platform != "linux" or sizeof(c_void_p) != 8:
            raise HelperError(1, "FAIL unsupported_platform")
        self._lib = ctypes.CDLL(client_path)
        self._pipe = 0
        self._user = 0
        self._cb_buf = create_string_buffer(64)

        self._lib.CreateInterface.argtypes = [c_char_p, POINTER(c_int)]
        self._lib.CreateInterface.restype = c_void_p
        self._lib.Steam_CreateSteamPipe.argtypes = []
        self._lib.Steam_CreateSteamPipe.restype = c_int
        self._lib.Steam_BReleaseSteamPipe.argtypes = [c_int]
        self._lib.Steam_BReleaseSteamPipe.restype = c_bool
        self._lib.Steam_ConnectToGlobalUser.argtypes = [c_int]
        self._lib.Steam_ConnectToGlobalUser.restype = c_int
        self._lib.Steam_ReleaseUser.argtypes = [c_int, c_int]
        self._lib.Steam_ReleaseUser.restype = None
        self._lib.Steam_BLoggedOn.argtypes = [c_int, c_int]
        self._lib.Steam_BLoggedOn.restype = c_bool
        self._lib.Steam_BGetCallback.argtypes = [c_int, c_void_p]
        self._lib.Steam_BGetCallback.restype = c_bool
        self._lib.Steam_FreeLastCallback.argtypes = [c_int]
        self._lib.Steam_FreeLastCallback.restype = None
        self._lib.Steam_GetAPICallResult.argtypes = [
            c_int,
            c_uint64,
            c_void_p,
            c_int,
            c_int,
            POINTER(c_bool),
        ]
        self._lib.Steam_GetAPICallResult.restype = c_bool

        rc = c_int(-1)
        client = self._lib.CreateInterface(STEAM_CLIENT_VERSION, byref(rc))
        if not client or rc.value != 0:
            raise HelperError(3, f"FAIL no_steamclient_iface {rc.value}")

        self._pipe = self._lib.Steam_CreateSteamPipe()
        if self._pipe <= 0:
            self._pipe = 0
            raise HelperError(2, "FAIL not_running")

        self._user = self._lib.Steam_ConnectToGlobalUser(self._pipe)
        if self._user <= 0:
            self._user = 0
            self.close()
            raise HelperError(2, "FAIL not_running")

        if not self._lib.Steam_BLoggedOn(self._user, self._pipe):
            self.close()
            raise HelperError(2, "FAIL not_logged_on")

        get_ugc = _vfn(client, VTABLE_CLIENT_GET_ISTEAMUGC, c_void_p, c_int, c_int, c_char_p)
        self._ugc = get_ugc(client, self._user, self._pipe, STEAM_UGC_VERSION)
        if not self._ugc:
            self.close()
            raise HelperError(4, "FAIL no_ugc")

        self._fn_subscribe = _vfn(self._ugc, VTABLE_UGC_SUBSCRIBE_ITEM, c_uint64, c_uint64)
        self._fn_num_sub = _vfn(self._ugc, VTABLE_UGC_GET_NUM_SUBSCRIBED, c_uint32)
        self._fn_state = _vfn(self._ugc, VTABLE_UGC_GET_ITEM_STATE, c_uint32, c_uint64)
        self._fn_dl_info = _vfn(
            self._ugc,
            VTABLE_UGC_GET_DOWNLOAD_INFO,
            c_bool,
            c_uint64,
            POINTER(c_uint64),
            POINTER(c_uint64),
        )
        self._fn_download = _vfn(self._ugc, VTABLE_UGC_DOWNLOAD_ITEM, c_bool, c_uint64, c_bool)

    def subscribe(self, pub_id: int) -> int:
        return int(self._fn_subscribe(self._ugc, c_uint64(pub_id)))

    def download(self, pub_id: int) -> bool:
        return bool(self._fn_download(self._ugc, c_uint64(pub_id), True))

    def item_state(self, pub_id: int) -> int:
        return int(self._fn_state(self._ugc, c_uint64(pub_id)))

    def num_subscribed(self) -> int:
        return int(self._fn_num_sub(self._ugc))

    def download_info(self, pub_id: int) -> tuple[int, int]:
        downloaded = c_uint64(0)
        total = c_uint64(0)
        self._fn_dl_info(self._ugc, c_uint64(pub_id), byref(downloaded), byref(total))
        return downloaded.value, total.value

    def subscribe_result(self, call_handle: int, pub_id: int) -> int | None:
        if not call_handle or not self._pipe:
            return None
        res_buf = create_string_buffer(struct.calcsize(SUBSCRIBE_RESULT_FMT))
        failed = c_bool(False)
        ok = self._lib.Steam_GetAPICallResult(
            self._pipe,
            c_uint64(call_handle),
            res_buf,
            len(res_buf),
            CALLBACK_SUBSCRIBE_RESULT,
            byref(failed),
        )
        if not ok:
            return None
        if failed.value:
            return -1
        eresult, file_id = struct.unpack(SUBSCRIBE_RESULT_FMT, res_buf.raw)
        if file_id == pub_id:
            return int(eresult)
        return None

    def pump(self) -> None:
        if not self._pipe:
            return
        while self._lib.Steam_BGetCallback(self._pipe, self._cb_buf):
            self._lib.Steam_FreeLastCallback(self._pipe)

    def close(self) -> None:
        if self._pipe and self._user:
            self._lib.Steam_ReleaseUser(self._pipe, self._user)
            self._user = 0
        if self._pipe:
            self._lib.Steam_BReleaseSteamPipe(self._pipe)
            self._pipe = 0


def open_backend():
    roots = steam_roots()
    api_override = os.environ.get("ANISPAPER_STEAM_API", "").strip()
    api_candidates: list[tuple[str, str | None]] = []
    if api_override:
        api_candidates.append((os.path.expanduser(api_override), None))
    for root in roots:
        linux64 = os.path.join(root, "linux64")
        cdir = linux64 if os.path.isdir(linux64) else None
        for rel in ("steamrt64/libsteam_api.so", "linux64/libsteam_api.so", "ubuntu12_64/libsteam_api.so"):
            cand = os.path.join(root, rel)
            if os.path.isfile(cand):
                api_candidates.append((cand, cdir))

    last_err: HelperError | None = None
    for api_path, cdir in api_candidates:
        try:
            return SteamApiBackend(api_path, cdir)
        except HelperError as exc:
            if exc.message in ("FAIL not_running", "FAIL not_logged_on"):
                raise
            last_err = exc
        except OSError as exc:
            last_err = HelperError(1, f"FAIL load_steam_api {exc}")

    for root in roots:
        for rel in ("linux64/steamclient.so", "steamrt64/steamclient.so"):
            cand = os.path.join(root, rel)
            if not os.path.isfile(cand):
                continue
            try:
                return SteamClientBackend(cand)
            except HelperError as exc:
                if exc.message in ("FAIL not_running", "FAIL not_logged_on"):
                    raise
                last_err = exc
            except OSError as exc:
                last_err = HelperError(1, f"FAIL load_steamclient {exc}")

    if last_err is not None:
        raise last_err
    raise HelperError(1, "FAIL no_steam_client")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--id", required=True)
    parser.add_argument("--timeout", type=int, default=900)
    parser.add_argument("--check", action="store_true", help="Read-only connectivity/state check")
    args = parser.parse_args()
    pub_id = int(args.id)

    stop = False

    def _on_signal(_signum, _frame) -> None:
        nonlocal stop
        stop = True

    signal.signal(signal.SIGTERM, _on_signal)
    signal.signal(signal.SIGINT, _on_signal)

    work = os.path.join(
        os.environ.get("XDG_DATA_HOME", os.path.expanduser("~/.local/share")),
        "anispaper",
        "steam-ugc",
    )
    os.makedirs(work, exist_ok=True)
    os.chdir(work)
    with open("steam_appid.txt", "w", encoding="ascii") as fh:
        fh.write(APP_ID + "\n")
    os.environ["SteamAppId"] = APP_ID
    os.environ["SteamGameId"] = APP_ID

    try:
        backend = open_backend()
    except HelperError as exc:
        print(exc.message, flush=True)
        return exc.code

    try:
        state = backend.item_state(pub_id)
        if args.check:
            print(f"READY subscribed={backend.num_subscribed()} state={state}", flush=True)
            return 0

        if (state & INSTALLED) and not (state & NEEDS_UPDATE):
            print("OK", flush=True)
            return 0

        sub_call = 0
        if not (state & SUBSCRIBED):
            sub_call = backend.subscribe(pub_id)
        queued = backend.download(pub_id)
        if queued or (state & (SUBSCRIBED | DOWNLOADING | PENDING | INSTALLED)):
            print("QUEUED 1", flush=True)
            reported_queued = True
        else:
            reported_queued = False

        now = time.monotonic()
        queue_deadline = now + 12.0
        deadline = now + max(30, args.timeout)
        last = ""
        sub_checked = False
        retried_download = False

        while not stop and time.monotonic() < deadline:
            backend.pump()
            if sub_call and not sub_checked:
                eresult = backend.subscribe_result(sub_call, pub_id)
                if eresult is not None:
                    sub_checked = True
                    if eresult != 1:
                        print(f"FAIL subscribe {eresult}", flush=True)
                        return 5
                    if not queued and not retried_download:
                        retried_download = True
                        queued = backend.download(pub_id)

            state = backend.item_state(pub_id)
            if not queued and not retried_download and (state & SUBSCRIBED):
                retried_download = True
                queued = backend.download(pub_id)

            active_state = bool(state & (SUBSCRIBED | DOWNLOADING | PENDING | INSTALLED))
            if (queued or active_state) and not reported_queued:
                print("QUEUED 1", flush=True)
                reported_queued = True

            downloaded, total = backend.download_info(pub_id)
            line = f"STATE {state} BYTES {downloaded} {total}"
            if line != last:
                print(line, flush=True)
                last = line

            if (state & INSTALLED) and not (state & NEEDS_UPDATE):
                print("OK", flush=True)
                return 0

            if not reported_queued and time.monotonic() >= queue_deadline:
                print("FAIL queue", flush=True)
                return 5

            time.sleep(0.35)

        if stop:
            print("FAIL cancelled", flush=True)
            return 130
        print("FAIL timeout", flush=True)
        return 1
    finally:
        backend.close()


if __name__ == "__main__":
    sys.exit(main())
