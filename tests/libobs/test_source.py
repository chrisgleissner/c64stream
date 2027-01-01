#!/usr/bin/env python3
"""Runs the built plugin in libobs against fake devices on the loopback network.

These cases need the whole plugin: discovery, settings, the retry worker and the
receivers. The fake devices use ports 80 and 64, so the test has to run as root.

Usage: test_source.py CASE SOURCE_HOST PLUGIN DATA_DIRECTORY
"""

import array
import os
import random
import shutil
import socket
import struct
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Callable

from lab import Device, Obs, now, pack_sound

SKIPPED = 77
WIRED_VIDEO = "ethernet video 127.0.0.1:11000"
WIRED_AUDIO = "ethernet audio 127.0.0.1:11001"
WIFI = ["wifi audio 127.0.0.1:11011", "wifi video 127.0.0.1:11010"]
WIRED = [WIRED_AUDIO, WIRED_VIDEO]


def wait_for(condition: Callable[[], bool], what: str, seconds: float = 20) -> None:
    end = now() + seconds
    while not condition():
        assert now() < end, f"timeout: {what}"
        time.sleep(0.1)


def wait_for_discovery(obs: Obs) -> None:
    """The discovery at the start has two passes over all local networks."""
    wait_for(lambda: any("discovery retry" in line for _, line in obs.log), "end of the discovery at the start", 60)


def unsaved_settings_stay(obs: Obs) -> None:
    """What the user has typed stays while a wired stream runs, and is used for
    the next start. The source asks the device for nothing meanwhile."""
    first = Device("AAAA01", "127.0.0.2")
    second = Device("BBBB02", "127.0.0.4", password="secret")
    obs.create(c64_host="127.0.0.2")
    wait_for(lambda: first.streams() == WIRED, "stream of the first device")
    wait_for_discovery(obs)
    assert obs.settings()["c64_device"] == "aaaa01"
    typed = {"c64_host": "127.0.0.4", "c64_password": "secret", "video_port": 12000}
    obs.update(**typed)
    expected = [WIRED_AUDIO, "ethernet video 127.0.0.1:12000"]
    wait_for(lambda: second.streams() == expected and not first.streams(), "stream of the second device")
    time.sleep(5)
    quiet_from = now()
    settings = obs.settings()
    time.sleep(50)
    assert obs.settings() == settings, f"{settings} became {obs.settings()}"
    assert {key: settings[key] for key in typed} == typed
    requests = [request for device in (first, second) for request in device.requests if request.at > quiet_from]
    assert not requests, f"requests during a healthy wired stream: {requests}"
    second.interrupt()
    wait_for(lambda: second.streams() == expected, "restart with the typed settings")
    assert not first.streams()


def find_devices_keeps_the_wifi_stream(obs: Obs) -> None:
    """Find Devices enters the other address of the device that already streams
    over it. The source must not stop its own stream as that of a previous
    device."""
    device = Device("AAAA01", "127.0.0.2", wifi="127.0.0.3")
    obs.create(c64_host="127.0.0.2")
    wait_for(lambda: device.streams() == WIRED, "stream over Ethernet")
    wait_for_discovery(obs)
    assert obs.settings()["c64_device_peer_host"] == "127.0.0.3"
    device.pull_cable()
    wait_for(lambda: device.streams() == WIFI, "stream over Wi-Fi")
    clicked_at = now()
    obs.do("click device_discovery")
    wait_for(lambda: obs.settings()["c64_host"] == "127.0.0.3", "the address of Find Devices")
    time.sleep(8)
    assert device.streams() == WIFI
    stops = [request for request in device.requests if request.at > clicked_at and ":stop_wifi" in request.path]
    assert not stops, f"stopped its own stream: {stops}"


def a_silent_device_is_searched(obs: Obs) -> None:
    """The Wi-Fi of the device is switched on after the start. Its address is
    searched when the cable is gone, without a change of the settings, and
    without the password at any address that is not confirmed."""
    device = Device("AAAA01", "127.0.0.2", password="secret")
    other = Device("CCCC03", "127.0.0.5")
    obs.create(c64_host="127.0.0.2", c64_password="secret")
    wait_for(lambda: device.streams() == WIRED, "stream over Ethernet")
    wait_for_discovery(obs)
    device.wifi = "127.0.0.7"
    device.up(device.wifi)
    settings = obs.settings()
    quiet_from = now()
    time.sleep(35)
    assert not [request for request in device.requests + other.requests if request.at > quiet_from]
    device.pull_cable()
    wait_for(lambda: device.streams() == WIFI, "stream over Wi-Fi")
    assert not other.streams()
    assert not [request for request in other.requests if request.password]
    asked = [request for request in device.requests if request.address == device.wifi]
    assert asked[0].password is None
    device.plug_cable()
    wait_for(lambda: device.streams() == WIRED, "back to Ethernet", 60)
    assert obs.settings() == settings


def the_wifi_address_works_without_ident(obs: Obs) -> None:
    """A device with a password that was entered by its Wi-Fi address, and that
    does not tell its identity. The picture comes from its wired address, which
    must not be asked with the password."""
    device = Device("AAAA01", "127.0.1.2", wifi="127.0.0.3", password="secret", ident=False)
    obs.create(c64_host="127.0.0.3", c64_password="secret")
    wait_for(lambda: any("FIRST VIDEO SUBMIT" in line for _, line in obs.log), "a picture")
    time.sleep(3)
    quiet_from = now()
    time.sleep(10)
    assert device.streams() == WIRED
    # A source without a picture would ask for the stream again.
    assert not [request for request in device.requests if request.at > quiet_from]
    assert not [request for request in device.requests if request.address == device.wired and request.password]


def no_packet_is_taken_for_one_of_the_other_link(obs: Obs) -> None:
    """The device goes on sending over the link that the source has left. Its
    packed sound is one byte longer than a wired packet, and played as such it is
    noise at full volume. So is the other data that it sends to the sound port."""
    noise = random.Random(1)
    packed = b""
    while len(packed) != 769:  # and the block number
        level = noise.randint(8, 100)
        packed = pack_sound([noise.randint(-level, level) for _ in range(768)])
    device = Device("AAAA01", "127.0.0.2", wifi="127.0.0.3")
    device.ignores_stops = True
    device.wired_sound = struct.pack("<h", 200) * 384
    device.wifi_sound = packed
    device.sends_junk = True
    device.receivers[("wifi", "audio")] = "127.0.0.1:11001"
    device.receivers[("wifi", "video")] = "127.0.0.1:11000"
    levels = {}

    def listen(name: str, seconds: float) -> None:
        obs.do("peak")
        time.sleep(seconds)
        levels[name] = int(obs.do("peak"))

    obs.create(c64_host="127.0.0.3")
    wait_for(lambda: WIRED_VIDEO in device.streams(), "stream over Ethernet")
    listen("Ethernet while Wi-Fi packets arrive", 8)
    device.interrupt("wifi")  # it belongs to another program, and is not taken from it
    obs.update(connection=2)
    wait_for(lambda: any(":start_wifi" in request.path for request in device.requests), "start over Wi-Fi")
    time.sleep(2)
    listen("Wi-Fi while wired packets arrive", 5)
    obs.update(connection=0)
    listen("change to Ethernet", 8)
    obs.update(connection=2)
    time.sleep(3)
    other = Device("BBBB02", "127.0.0.4")
    other.delay = 3
    other.wired_sound = device.wired_sound
    obs.update(c64_host="127.0.0.4", connection=0)
    listen("change to another device", 10)
    print(levels)
    # The resampler of OBS may go beyond a step of the level.
    assert levels.pop("Wi-Fi while wired packets arrive") in range(1, 130), levels
    assert all(level in range(200, 300) for level in levels.values()), levels


def one_address_for_both_links_is_enough(obs: Obs) -> None:
    """Both interfaces of the device have the same address, and it goes on
    sending over the link that the source has left."""
    noise = random.Random(1)
    device = Device("AAAA01", "127.0.0.2", wifi="127.0.0.2")
    device.ignores_stops = True
    device.wired_sound = struct.pack("<h", 200) * 384
    while len(device.wifi_sound) != 769:
        level = noise.randint(8, 100)
        device.wifi_sound = pack_sound([noise.randint(-level, level) for _ in range(768)])
    levels = []
    # An OBS that was killed has left a Wi-Fi stream to the ports that are now for Ethernet.
    device.ignores_stops = False
    device.receivers[("wifi", "video")] = "127.0.0.1:11000"
    device.receivers[("wifi", "audio")] = "127.0.0.1:11001"
    obs.create(c64_host="127.0.0.2", connection=1, video_port=11000, audio_port=11001)
    wait_for(lambda: device.streams() == WIRED, "only the stream over Ethernet")
    time.sleep(8)
    obs.do("peak")
    time.sleep(3)
    level = int(obs.do("peak"))
    assert level in range(200, 300), level
    device.ignores_stops = True
    for connection, streams in ((1, WIRED), (2, WIFI), (1, WIRED), (2, WIFI)):
        obs.update(connection=connection)
        wait_for(lambda: set(streams) <= set(device.streams()), "stream over the other link")
        time.sleep(3)  # the sound of the link before has been played
        obs.do("peak")
        time.sleep(6)
        levels.append(int(obs.do("peak")))
    print(levels)
    assert device.streams() == sorted(WIRED + WIFI)
    assert all(level in range(200, 300) for level in levels[0::2]), levels
    assert all(level in range(1, 130) for level in levels[1::2]), levels

    # The wired sound plays while packed packets arrive at the reused port.
    device.wifi_sound = pack_sound([4000] * 768)
    device.late_wifi = "127.0.0.1:11011"
    device.interrupt("wifi")
    obs.do("peak")
    obs.update(connection=1, video_port=11010, audio_port=11011)
    wait_for(lambda: "ethernet audio 127.0.0.1:11011" in device.streams(), "stream at the other ports")
    time.sleep(3)
    level = int(obs.do("peak"))
    device.late_wifi = ""
    assert level in range(200, 300), level

    # Nothing is between the last look at the receivers and the start.
    targets = [(request.method, request.path) for request in device.requests
               if "/v1/streams" in request.path]  # not those of the palette and the search
    starts = [i for i, (method, target) in enumerate(targets) if method == "PUT" and "video:start" in target]
    assert len(starts) >= 5
    assert all(targets[i - 1] == ("GET", "/v1/streams") for i in starts), targets


class Client:
    """Another program that has streams of the device."""

    def __init__(self, device: Device, links: tuple[str, ...]):
        self.device = device
        self.streams = []
        self.numbers: dict[str, list[int]] = {}
        for link in links:
            for kind in ("video", "audio"):
                sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                sock.bind(("127.0.0.9", 0))
                to = f"127.0.0.9:{sock.getsockname()[1]}"
                device.receivers[(link, kind)] = to
                self.streams.append(f"{link} {kind} {to}")
                self.numbers[f"{link} {kind}"] = []
                threading.Thread(target=self._receive, args=(sock, self.numbers[f"{link} {kind}"]), daemon=True).start()

    @staticmethod
    def _receive(sock: socket.socket, numbers: list[int]) -> None:
        while True:
            numbers.append(int.from_bytes(sock.recv(2000)[:2], "little"))

    def check(self) -> None:
        assert set(self.streams) <= set(self.device.streams()), f"{self.streams} became {self.device.streams()}"
        for name, numbers in self.numbers.items():
            assert len(numbers) > 100, f"{name}: no packets"
            assert all(b - a == 1 for a, b in zip(numbers, numbers[1:])), f"{name}: a gap or a restart"


def a_stream_in_use_is_never_interrupted(obs: Obs) -> None:
    """Another program has the stream over Ethernet, over Wi-Fi or over both.
    With every setting of Connection it goes on without a gap."""
    first = True
    for links in (("ethernet",), ("wifi",), ("ethernet", "wifi")):
        for connection in (0, 1, 2):
            if not first:
                obs.restart()
            first = False
            device = Device("AAAA01", "127.0.0.2", wifi="127.0.0.3")
            client = Client(device, links)
            free = {0: ("ethernet", "wifi"), 1: ("ethernet",), 2: ("wifi",)}[connection]
            use = next((link for link in free if link not in links), None)
            expected = sorted(client.streams + {"ethernet": WIRED, "wifi": WIFI, None: []}[use])
            obs.create(c64_host="127.0.0.2", connection=connection)
            wait_for(lambda: device.streams() == expected, f"{links} in use, connection {connection}")
            time.sleep(6)
            assert device.streams() == expected
            client.check()
            interrupting = [request.path for request in device.requests if request.method == "PUT" and any(
                request.path.partition(":")[2].partition("?")[0] in (("start_wifi", "stop_wifi") if link == "wifi"
                                                                     else ("start", "stop")) for link in links)]
            assert not interrupting, interrupting
            if use:
                obs.do("close")
                wait_for(lambda: device.streams() == sorted(client.streams), "end of the stream of the source")
                client.check()
            elif connection == 1:
                obs.do("click wifi_take_over")
                wait_for(lambda: set(WIRED) <= set(device.streams()), "stream after the click")
                assert not [stream for stream in client.streams if "ethernet" in stream and stream in device.streams()]
            device.down(device.wired)
            device.down("127.0.0.3")
            device.interrupt()


def a_busy_device_is_not_told_to_stop(obs: Obs) -> None:
    """A device whose stream list gets no answer is left alone, at the start and
    when another one is chosen. Firmware without the list is told to stop."""
    busy = Device("AAAA01", "127.0.0.2")
    busy.list_status = 503
    client = Client(busy, ("ethernet",))
    old = Device("AAAA02", "127.0.0.4")
    old.list_status = 404
    new = Device("AAAA03", "127.0.0.5")
    obs.create(c64_host="127.0.0.2", connection=1)
    wait_for(lambda: busy.lists_asked > 2, "several attempts")
    # Another device is chosen while a start waits for the list, so the first one is stopped, too.
    busy.list_delay = 1
    asked = busy.lists_asked
    wait_for(lambda: busy.lists_asked > asked, "a start in progress")
    busy.list_delay = 0
    obs.update(c64_host="127.0.0.4")
    wait_for(lambda: old.streams() == WIRED, "stream of the second device")
    wait_for(lambda: any("giving up stopping 127.0.0.2" in line for _, line in obs.log), "all attempts to stop", 40)
    client.check()
    told = [r.path for r in busy.requests if r.method == "PUT" and "/v1/streams/" in r.path]
    assert not told, told
    obs.update(c64_host="127.0.0.5")
    wait_for(lambda: new.streams() == WIRED and not old.streams(), "the third device in place of the second")


def a_running_source_is_closed(obs: Obs) -> None:
    """Sources are created and closed again, also while they stream. The mutex
    check of source_host sees every mutex that is used too early or too late."""
    device = Device("AAAA01", "127.0.0.2")

    def send_pops() -> None:  # the measurement of picture against sound notes each one
        while True:
            device.wired_sound = struct.pack("<h", 20000) * 384
            time.sleep(0.02)
            device.wired_sound = bytes(768)
            time.sleep(0.02)

    threading.Thread(target=send_pops, daemon=True).start()
    for old_firmware in (False, True):
        device.list_status = 404 if old_firmware else 200
        for _ in range(3):
            obs.create(c64_host="127.0.0.2")
            wait_for(lambda: device.streams() == WIRED, "stream")
            time.sleep(1)
            device.list_delay = 0.3  # the receivers go on while the source asks for the list
            assert obs.do("close").startswith("closed")
            device.list_delay = 0.0
            # The discovery at the start holds the source for a moment.
            wait_for(lambda: not device.streams(), "end of the stream")
    obs.create(c64_host="127.0.0.2")
    assert obs.do("close").startswith("closed")  # before the stream has started


def holes(samples: "array.array[float]") -> list[float]:
    """The times, in seconds, of silence for 1 ms or more between sound."""
    loud = [i for i in range(0, len(samples) - 48, 48) if max(map(abs, samples[i:i + 48])) > 0.01]
    return [round(a / 48000, 2) for a, b in zip(loud, loud[1:]) if b - a > 48]


def lost_sound_leaves_no_hole_in_the_mix(obs: Obs) -> None:
    """A lost block is filled when the next one has arrived. The mixer must not
    have played its time by then, nor that of packets that come late. OBS plays
    a source later for good once that has happened, so only the first hole of a
    process shows."""
    device = Device("AAAA01", "127.0.0.2", wifi="127.0.0.3")
    device.tone = True
    found = []
    for run in range(6):
        if run:
            obs.restart()
            device.interrupt()
            device.lose = 0.0
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "mix"
            obs.do(f"mix {file}")
            obs.create(c64_host="127.0.0.2", connection=2, video_port=11000, audio_port=11001)  # as discovery sets them
            wait_for(lambda: device.streams() == WIFI, "stream over Wi-Fi")
            time.sleep(4)
            if run % 2:
                device.lose = 0.03
                time.sleep(10)
            else:
                device.pause = 0.06
                time.sleep(1)
            samples = array.array("f", file.read_bytes()[: file.stat().st_size // 4 * 4])
        assert max(samples) > 0.2, "no sound"
        found.append(("3 % lost" if run % 2 else "a pause of 60 ms", holes(samples)))
    print(found)
    assert not any(times for _, times in found), found


CASES = [unsaved_settings_stay, find_devices_keeps_the_wifi_stream, a_silent_device_is_searched,
         the_wifi_address_works_without_ident, no_packet_is_taken_for_one_of_the_other_link,
         one_address_for_both_links_is_enough, a_stream_in_use_is_never_interrupted,
         a_busy_device_is_not_told_to_stop,
         a_running_source_is_closed,
         lost_sound_leaves_no_hole_in_the_mix]


def main() -> int:
    name, host, plugin, data = sys.argv[1:]
    case = next(case for case in CASES if case.__name__ == name)
    if os.geteuid() != 0 or not shutil.which("Xvfb"):
        print("skipped: needs root for ports 80 and 64, and Xvfb")
        return SKIPPED
    with tempfile.TemporaryDirectory() as home:
        obs = Obs(host, plugin, data, Path(home))
        try:
            case(obs)
        except BaseException:
            for at, line in obs.log:
                print(f"{at:7.2f} {line}")
            raise
        finally:
            obs.stop()
    print(f"{name}: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
