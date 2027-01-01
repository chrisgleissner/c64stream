#!/usr/bin/env python3
"""Runs the packaged plugin in the libobs of an installed OBS Studio, on Windows,
macOS and Linux.

Loading the plugin is not enough: version 1.3.0-rc1 loaded, but crashed OBS on
Windows as soon as a source was created (issue #153). For each kind of firmware,
a source is created, its properties are opened, it receives picture and sound
from a fake device, and it is closed while it streams.

Usage: smoke.py --libobs FILE --plugin FILE --data DIRECTORY [--firmware KIND]
"""

import argparse
import ctypes
import os
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable, Optional

from lab import Device

ADDRESS = "127.0.0.1"
WIRED = [f"ethernet audio {ADDRESS}:21001", f"ethernet video {ADDRESS}:21000"]
WIFI = [f"wifi audio {ADDRESS}:21011", f"wifi video {ADDRESS}:21010"]


class WithStreamList(Device):
    """Firmware with streams over Wi-Fi. Its cable is connected."""

    expected = WIRED


class WithoutCable(Device):
    """Firmware with streams over Wi-Fi, which is its only connection."""

    expected = WIFI

    def handle(self, method: str, address: str, target: str, password: Optional[str]) -> tuple[int, dict[str, Any]]:
        if target.partition("?")[0].endswith(":start"):
            return 503, {"errors": ["Not connected."]}
        return super().handle(method, address, target, password)


class WithoutWifiStreams(Device):
    """All released firmware with a REST API: no stream list, and no requests for
    streams over Wi-Fi. Each of these gets a 404."""

    expected = WIRED

    def handle(self, method: str, address: str, target: str, password: Optional[str]) -> tuple[int, dict[str, Any]]:
        path = target.partition("?")[0]
        if path == "/v1/streams" or path.endswith("_wifi"):
            return 404, {"errors": ["Not found."]}
        return super().handle(method, address, target, password)


class WithoutRest(Device):
    """Firmware without a REST API, or with its web service switched off. Streams
    are started over TCP port 64."""

    expected = WIRED

    def up(self, address: str) -> None:
        control = socket.create_server((address, 64), backlog=64)
        threading.Thread(target=self._serve, args=(control,), daemon=True).start()

    def _serve(self, control: socket.socket) -> None:
        while True:
            client, _ = control.accept()
            with client:
                client.settimeout(2)
                try:
                    data = client.recv(200)
                except OSError:
                    continue
            if len(data) < 4 or data[1] != 0xFF or data[0] & 0x0F > 1:
                continue
            key = ("ethernet", "audio" if data[0] & 0x0F else "video")
            with self._lock:
                if data[0] & 0xF0 == 0x20:
                    self.receivers[key] = data[6:].decode()
                else:
                    self.receivers.pop(key, None)


FIRMWARE = {"without_rest": WithoutRest, "without_wifi_streams": WithoutWifiStreams,
            "with_wifi_streams": WithStreamList, "without_cable": WithoutCable, "switched_off": None}


class _Text(ctypes.Structure):
    _fields_ = [("array", ctypes.c_void_p), ("len", ctypes.c_size_t), ("capacity", ctypes.c_size_t)]


TASK = ctypes.CFUNCTYPE(None, ctypes.c_void_p)
TASK_HANDLER = ctypes.CFUNCTYPE(None, TASK, ctypes.c_void_p, ctypes.c_bool)
LOG_HANDLER = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_void_p)


class Obs:
    """The functions of libobs that the test needs, without headers or a compiler."""

    def __init__(self, libobs: Path, plugin: Path, data: Path, home: Path):
        if sys.platform == "win32":
            os.add_dll_directory(str(libobs.parent))
            os.chdir(libobs.parent)
        self.lib = ctypes.CDLL(str(libobs))
        pointer, text, flag, number = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_bool, ctypes.c_int
        for name, result, arguments in (
            ("base_set_log_handler", None, [LOG_HANDLER, pointer]),
            ("dstr_vprintf", None, [pointer, text, pointer]),
            ("bfree", None, [pointer]),
            ("obs_startup", flag, [text, text, pointer]),
            ("obs_set_ui_task_handler", None, [TASK_HANDLER]),
            ("obs_reset_audio", flag, [pointer]),
            ("obs_open_module", number, [pointer, text, text]),
            ("obs_init_module", flag, [pointer]),
            ("obs_data_create", pointer, []),
            ("obs_data_release", None, [pointer]),
            ("obs_data_set_string", None, [pointer, text, text]),
            ("obs_data_set_int", None, [pointer, text, ctypes.c_longlong]),
            ("obs_data_set_bool", None, [pointer, text, flag]),
            ("obs_source_create", pointer, [text, text, pointer, pointer]),
            ("obs_source_properties", pointer, [pointer]),
            ("obs_properties_get", pointer, [pointer, text]),
            ("obs_properties_destroy", None, [pointer]),
            ("obs_source_update", None, [pointer, pointer]),
            ("obs_source_remove", None, [pointer]),
            ("obs_source_release", None, [pointer]),
        ):
            function = getattr(self.lib, name)
            function.restype, function.argtypes = result, arguments
        self.log: list[str] = []
        self._handler = LOG_HANDLER(self._note)
        self.lib.base_set_log_handler(self._handler, None)
        assert self.lib.obs_startup(b"en-US", str(home).encode(), None), "obs_startup"
        self._tasks: queue.Queue[tuple[Any, int]] = queue.Queue()
        self._task_handler = TASK_HANDLER(lambda task, param, _wait: self._tasks.put((task, param)))
        self.lib.obs_set_ui_task_handler(self._task_handler)
        audio = (ctypes.c_uint32 * 2)(48000, 2)  # struct obs_audio_info: stereo
        assert self.lib.obs_reset_audio(audio), "obs_reset_audio"
        module = pointer()
        result = self.lib.obs_open_module(ctypes.byref(module), str(plugin).encode(), str(data).encode())
        assert result == 0, f"obs_open_module returned {result}"
        assert self.lib.obs_init_module(module), "obs_init_module"

    def _note(self, _level: int, text: bytes, arguments: int, _param: int) -> None:
        line = _Text()
        self.lib.dstr_vprintf(ctypes.byref(line), text, arguments)
        message = ctypes.string_at(line.array).decode(errors="replace") if line.array else ""
        self.lib.bfree(line.array)
        self.log.append(message)
        print(message, flush=True)

    def settings(self, **values: Any) -> int:
        data: int = self.lib.obs_data_create()
        for key, value in values.items():
            if isinstance(value, bool):
                self.lib.obs_data_set_bool(data, key.encode(), value)
            elif isinstance(value, int):
                self.lib.obs_data_set_int(data, key.encode(), value)
            else:
                self.lib.obs_data_set_string(data, key.encode(), value.encode())
        return data

    def create(self, **values: Any) -> int:
        data = self.settings(**values)
        source: int = self.lib.obs_source_create(b"c64_source", b"smoke", data, None)
        self.lib.obs_data_release(data)
        assert source, "obs_source_create"
        return source

    def open_properties(self, source: int) -> None:
        properties = self.lib.obs_source_properties(source)
        assert properties and self.lib.obs_properties_get(properties, b"c64_host"), "obs_source_properties"
        self.lib.obs_properties_destroy(properties)

    def close(self, source: int) -> None:
        self.log.clear()
        self.lib.obs_source_remove(source)
        self.lib.obs_source_release(source)
        # The search for devices holds the source until it has ended.
        self.wait_for(lambda: self.has_logged("C64 Stream source destroyed"), "destruction of the source")

    def has_logged(self, text: str) -> bool:
        return any(text in line for line in list(self.log))

    def wait_for(self, condition: Callable[[], bool], what: str, seconds: float = 30) -> None:
        """Runs the UI tasks meanwhile, as the main thread of OBS does."""
        end = time.monotonic() + seconds
        while not condition():
            assert time.monotonic() < end, f"timeout: {what}"
            while not self._tasks.empty():
                task, param = self._tasks.get()
                task(param)
            time.sleep(0.02)


def run(firmware: str, libobs: Path, plugin: Path, data: Path) -> None:
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as home:
        obs = Obs(libobs, plugin, data, Path(home))
        obs.close(obs.create())  # as "Add Source" does it, with the default settings
        kind = FIRMWARE[firmware]
        device = kind("AAAA01", ADDRESS, wifi=ADDRESS if kind is WithoutCable else "") if kind else None
        for _ in range(2):
            obs.log.clear()
            source = obs.create(c64_host=ADDRESS, obs_ip_address=ADDRESS, auto_detect_ip=False, dns_server_ip="",
                                video_port=21000, audio_port=21001, debug_logging=True)
            obs.open_properties(source)
            if device:
                obs.wait_for(lambda: device.streams() == device.expected, "start of the streams")
                if device.expected == WIRED:  # the fake Wi-Fi packets hold no picture
                    for what in ("VIDEO", "AUDIO"):
                        obs.wait_for(lambda: obs.has_logged(f"FIRST {what} SUBMIT"), what)
                assert not [r for r in device.requests if "_wifi" in r.path and device.expected == WIRED]
            time.sleep(1)
            obs.open_properties(source)
            obs.close(source)
            if device:
                assert not device.streams(), f"still streams: {device.streams()}"
    print("PASSED", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser()
    for name in ("--libobs", "--plugin", "--data"):
        parser.add_argument(name, type=Path, required=True)
    parser.add_argument("--firmware", choices=list(FIRMWARE))
    arguments = parser.parse_args()
    if arguments.firmware:
        try:
            run(arguments.firmware, *(p.resolve() for p in (arguments.libobs, arguments.plugin, arguments.data)))
        except BaseException as error:  # noqa: B902 (also the access violation that ctypes reports)
            print(f"FAILED: {type(error).__name__}: {error}", flush=True)
            os._exit(1)
        os._exit(0)  # without the shutdown of libobs, whose threads call back into Python
    for port in (80, 64):
        try:
            socket.create_server((ADDRESS, port)).close()
        except OSError as error:
            print(f"The fake device needs port {port} of {ADDRESS}: {error}", flush=True)
            return 2
    failed = []
    for firmware in FIRMWARE:  # a process each, so a crash is one failure
        command = [sys.executable, __file__, *sys.argv[1:], "--firmware", firmware]
        try:
            result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=150)
            output, code = result.stdout.decode(errors="replace"), result.returncode
        except subprocess.TimeoutExpired as error:
            output, code = (error.stdout or b"").decode(errors="replace"), -1
        passed = code == 0 and "PASSED" in output.splitlines()
        print(f"{firmware}: {'passed' if passed else f'FAILED (exit code {code})'}", flush=True)
        if not passed:
            failed.append(firmware)
            print("\n".join("    " + line for line in output.splitlines()[-60:]), flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    if sys.platform == "win32":
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[union-attr]
    sys.exit(main())
