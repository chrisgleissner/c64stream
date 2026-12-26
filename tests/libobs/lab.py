"""A fake Ultimate with two network connections, and the built plugin in libobs."""

import http.server
import json
import math
import os
import queue
import random
import shutil
import socket
import struct
import subprocess
import threading
import time
import urllib.parse
from pathlib import Path
from typing import Any, NamedTuple, Optional

START = time.monotonic()


def now() -> float:
    return time.monotonic() - START


class Request(NamedTuple):
    at: float
    address: str
    method: str
    path: str
    password: Optional[str]


def pack_sound(samples: list[int]) -> bytes:
    """A block of 384 stereo pairs as a packet of the Wi-Fi stream, without the
    block number (doc/c64/c64u-stream-spec.md)."""
    bits: list[int] = []
    before, mean = [0, 0], [1024, 1024]
    for i in range(0, len(samples), 2):
        for channel, value in enumerate((samples[i], samples[i + 1] - samples[i])):
            error = value - before[channel]
            before[channel] = value
            u = 2 * error if error >= 0 else -2 * error - 1
            k = (mean[channel] >> 4).bit_length()
            q = min(u >> k, 8)
            bits += [1] * q + ([0] if q < 8 else [])
            bits += [u >> bit & 1 for bit in range(k if q < 8 else 20)]
            mean[channel] += u - (mean[channel] >> 3)
    code = bytearray((len(bits) + 7) // 8)
    for at, bit in enumerate(bits):
        code[at >> 3] |= bit << (at & 7)
    # With the block number it would have the 770 bytes of a wired packet.
    return bytes([0, 0]) + bytes(code) + bytes(len(code) == 766)


FORMATS = {("ethernet", "video"): "raw", ("wifi", "video"): "context",
           ("ethernet", "audio"): "pcm", ("wifi", "audio"): "rice"}


class Device:
    """Answers at port 80 (REST) and port 64 (ident) of each address that is up,
    and sends the streams that were asked for."""

    def __init__(self, unique_id: str, wired: str, wifi: str = "", password: str = "", ident: bool = True):
        self.unique_id = unique_id
        self.wired = wired
        self.wifi = wifi
        self.password = password
        self.ident = ident
        self.late_wifi = ""  # receives Wi-Fi sound that the list does not show
        self.ignores_stops = False
        self.list_status = 200  # answer to the stream list; 404 as firmware without it
        self.list_delay = 0.0  # seconds before that answer
        self.lists_asked = 0
        self.delay = 0.0  # seconds before a stream starts
        self.wired_sound = bytes(768)
        self.wifi_sound = bytes([4, 0]) + bytes(100)
        self.sends_junk = False  # data that is no sound, to the sound port
        self.tone = False  # sound over Wi-Fi in real time, a tone of 1 kHz at a peak of 8,000
        self.lose = 0.0  # the part of its blocks that is lost
        self.pause = 0.0  # seconds that all packets wait, once
        self.receivers: dict[tuple[str, str], str] = {}  # (interface, stream) -> destination
        self.requests: list[Request] = []
        self._servers: dict[str, tuple[Any, ...]] = {}
        self._lock = threading.RLock()
        self.up(wired)
        if wifi and wifi != wired:
            self.up(wifi)
        threading.Thread(target=self._send, daemon=True).start()
        threading.Thread(target=self._send_tone, daemon=True).start()

    def up(self, address: str) -> None:
        handler = type("Handler", (_Handler,), {"device": self, "address": address})
        rest = _Server((address, 80), handler)
        threading.Thread(target=rest.serve_forever, args=(0.05,), daemon=True).start()
        control = socket.create_server((address, 64))
        ident = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        ident.bind((address, 64))
        threading.Thread(target=self._answer_ident, args=(ident, address), daemon=True).start()
        self._servers[address] = (rest, control, ident)

    def down(self, address: str) -> None:
        rest, control, ident = self._servers.pop(address)
        rest.shutdown()
        rest.server_close()
        control.close()
        try:
            ident.shutdown(socket.SHUT_RDWR)  # wakes its thread
        except OSError:
            pass
        ident.close()

    def pull_cable(self) -> None:
        self.down(self.wired)
        self.interrupt("ethernet")

    def plug_cable(self) -> None:
        self.up(self.wired)

    def interrupt(self, interface: str = "") -> None:
        """Ends the streams, as a reset of the device or another client does."""
        with self._lock:
            for key in [key for key in self.receivers if key[0] == interface or not interface]:
                del self.receivers[key]

    def streams(self) -> list[str]:
        with self._lock:
            return sorted(f"{interface} {stream} {to}" for (interface, stream), to in self.receivers.items())

    def handle(self, method: str, address: str, target: str, password: Optional[str]) -> tuple[int, dict[str, Any]]:
        url = urllib.parse.urlparse(target)
        if ":start" in url.path:
            time.sleep(self.delay)
        if url.path == "/v1/streams":
            self.lists_asked += 1
            time.sleep(self.list_delay)
        with self._lock:
            self.requests.append(Request(now(), address, method, urllib.parse.unquote(target), password))
            if self.password and password != self.password:
                return 403, {"errors": ["Forbidden."]}
            if (method, url.path) == ("GET", "/v1/info"):
                return 200, {"product": "Ultimate 64", "hostname": "u64", "unique_id": self.unique_id, "errors": []}
            if (method, url.path) == ("GET", "/v1/streams") and self.list_status != 200:
                return self.list_status, {"errors": ["No list."]}
            if (method, url.path) == ("GET", "/v1/streams"):
                return 200, {"streams": [{"stream": stream, "interface": interface, "ip": to,
                                          "source_ip": self.wired if interface == "ethernet" else self.wifi,
                                          "encoding": FORMATS[interface, stream]}
                                         for (interface, stream), to in self.receivers.items()], "errors": []}
            stream, _, action = url.path.rpartition("/")[2].partition(":")
            if method != "PUT" or not action:
                return 404, {"errors": ["Not found."]}
            interface = "wifi" if action.endswith("_wifi") else "ethernet"
            if action.startswith("stop") and self.ignores_stops:
                return 503, {"errors": ["Not possible."]}
            if action.startswith("stop"):
                self.receivers.pop((interface, stream), None)
            elif (self.wifi if interface == "wifi" else self.wired) not in self._servers:
                return 503, {"errors": ["Not connected."]}
            else:
                self.receivers[(interface, stream)] = urllib.parse.parse_qs(url.query)["ip"][0]
            return 200, {"errors": []}

    def _answer_ident(self, sock: socket.socket, address: str) -> None:
        while True:
            try:
                data, sender = sock.recvfrom(300)
            except OSError:
                return
            if not data:
                return
            with self._lock:
                self.requests.append(Request(now(), address, "IDENT", data.decode("latin1"), None))
            if self.ident and data.startswith(b"json"):
                answer = {"product": "Ultimate 64", "hostname": "u64", "your_string": data[4:36].decode(),
                          "unique_id": self.unique_id}
                sock.sendto(json.dumps(answer).encode(), sender)

    def _send(self) -> None:
        """Wired packets hold a picture. The content of the Wi-Fi packets does not
        matter to the choice of the connection."""
        sockets: dict[str, socket.socket] = {}
        counters: dict[tuple[str, str], int] = {}

        def send(interface: str, stream: str, to: str, content: bytes) -> None:
            address = self.wifi if interface == "wifi" else self.wired
            if address not in sockets:
                sockets[address] = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                sockets[address].bind((address, 0))
            host, _, port = to.rpartition(":")
            count = counters.get((interface, stream), 0)
            counters[(interface, stream)] = count + 1
            sockets[address].sendto(struct.pack("<H", count & 0xFFFF) + content, (host, int(port)))

        frame = 0
        while True:
            time.sleep(0.02)
            frame += 1
            with self._lock:
                receivers = dict(self.receivers)
            if self.late_wifi:
                send("wifi", "audio", self.late_wifi, self.wifi_sound)
            for (interface, stream), to in receivers.items():
                if self.tone and interface == "wifi":
                    continue
                if interface == "wifi":
                    if stream == "video":
                        send(interface, stream, to,
                             struct.pack("<HHHBBH", frame & 0xFFFF, 0x8000, 384, 136, 4, 2) + bytes(100))
                    else:
                        send(interface, stream, to, self.wifi_sound)
                elif stream == "video":
                    for part in range(60 if frame % 5 == 0 else 0):  # every fifth picture is enough
                        line = part * 4 | (0x8000 if part == 59 else 0)
                        send(interface, stream, to,
                             struct.pack("<HHHBBH", frame & 0xFFFF, line, 384, 4, 4, 0) + bytes(768))
                else:
                    for _ in range(5):
                        send(interface, stream, to, self.wired_sound)
                if stream == "audio" and self.sends_junk and frame % 5 == 0:
                    host, _, port = to.rpartition(":")
                    for size in (770, random.randint(1, 1440)):
                        sockets[self.wifi if interface == "wifi" else self.wired].sendto(random.randbytes(size),
                                                                                         (host, int(port)))


    def _send_tone(self) -> None:
        """Picture and sound over Wi-Fi at their own times."""
        samples = [round(8000 * math.sin(math.pi * (i // 2) / 24)) for i in range(768)]
        block = pack_sound(samples)
        chance = random.Random(5)
        while not self.tone:
            time.sleep(0.01)
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind((self.wifi, 0))
        sent = {"audio": 0, "video": 0}
        started = time.monotonic()
        while True:
            time.sleep(0.001)
            pause, self.pause = self.pause, 0.0
            time.sleep(pause)
            with self._lock:
                receivers = dict(self.receivers)
            for stream, interval in (("audio", 384 / 47982.887), ("video", 0.01995)):
                while sent[stream] * interval <= time.monotonic() - started:
                    number = sent[stream] & 0xFFFF
                    sent[stream] += 1
                    host, _, port = receivers.get(("wifi", stream), "").rpartition(":")
                    if not host or (stream == "audio" and chance.random() < self.lose):
                        continue
                    if stream == "audio":
                        packet = struct.pack("<H", number) + block
                    else:
                        packet = struct.pack("<HHHHBBH", number, number, 0x8000, 384, 136, 4, 2) + bytes(100)
                    sock.sendto(packet, (host, int(port)))


class _Server(http.server.ThreadingHTTPServer):
    request_queue_size = 64
    daemon_threads = True


class _Handler(http.server.BaseHTTPRequestHandler):
    device: Device
    address: str

    def log_message(self, format: str, *args: Any) -> None:  # noqa: A002 (name of the base class)
        pass

    def _reply(self) -> None:
        self.rfile.read(int(self.headers.get("Content-Length") or 0))
        status, content = self.device.handle(self.command, self.address, self.path, self.headers.get("X-Password"))
        body = json.dumps(content).encode()
        try:
            self.send_response(status)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except OSError:
            pass

    do_GET = do_PUT = do_POST = _reply


class Obs:
    """One source of the plugin in libobs (source_host.c)."""

    def __init__(self, host: str, plugin: str, data: str, home: Path):
        self._arguments = (host, plugin, data, home)
        read, write = os.pipe()
        self.display = subprocess.Popen([shutil.which("Xvfb") or "Xvfb", "-displayfd", str(write)], pass_fds=[write],
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        os.close(write)
        with os.fdopen(read) as number:
            display = ":" + number.readline().strip()
        home.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home), DISPLAY=display, LIBGL_ALWAYS_SOFTWARE="1")
        self.log: list[tuple[float, str]] = []
        self._answers: queue.Queue[str] = queue.Queue()
        self.process = subprocess.Popen([host, plugin, data, str(home / "obs")], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, text=True,
                                        errors="replace")
        threading.Thread(target=self._read, daemon=True).start()
        if self._answers.get(timeout=30) != "ready":
            raise RuntimeError("libobs did not start:\n" + "\n".join(line for _, line in self.log))

    def restart(self) -> None:
        """A new process, as if OBS had been started again."""
        self.stop()
        Obs.__init__(self, *self._arguments)

    def _read(self) -> None:
        assert self.process.stdout
        for line in self.process.stdout:
            if line.startswith("= "):
                self._answers.put(line[2:].strip())
            else:
                self.log.append((now(), line.rstrip()))

    def do(self, command: str) -> str:
        assert self.process.stdin
        self.process.stdin.write(command + "\n")
        self.process.stdin.flush()
        return self._answers.get(timeout=30)

    def set(self, **settings: Any) -> None:
        for key, value in settings.items():
            kind = "bool" if isinstance(value, bool) else "int" if isinstance(value, int) else "string"
            self.do(f"set {key} {kind} {int(value) if isinstance(value, bool) else value}")

    def create(self, **settings: Any) -> None:
        self.set(obs_ip_address="127.0.0.1", auto_detect_ip=False, dns_server_ip="", debug_logging=True, **settings)
        self.do("create")

    def update(self, **settings: Any) -> None:
        self.set(**settings)
        self.do("update")

    def settings(self) -> dict[str, Any]:
        return dict(json.loads(self.do("settings")))

    def stop(self) -> None:
        self.process.kill()
        self.process.wait()
        self.display.terminate()
        self.display.wait()
