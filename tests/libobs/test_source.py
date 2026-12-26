#!/usr/bin/env python3
"""Runs the built plugin in libobs against fake devices on the loopback network.

These cases need the whole plugin: discovery, settings, the retry worker and the
receivers. The fake devices use ports 80 and 64, so the test has to run as root.

Usage: test_source.py CASE SOURCE_HOST PLUGIN DATA_DIRECTORY
"""

import os
import random
import shutil
import struct
import sys
import tempfile
import time
from pathlib import Path
from typing import Callable

from lab import Device, Obs, now, pack_sound

SKIPPED = 77
WIRED_VIDEO = "ethernet video 127.0.0.1:11000"
WIRED_AUDIO = "ethernet audio 127.0.0.1:11001"
WIFI = ["wifi audio 127.0.0.1:11001", "wifi video 127.0.0.1:11000"]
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
    wait_for(lambda: any("accepting it" in line for _, line in obs.log), "packets from the wired address")
    time.sleep(3)
    quiet_from = now()
    time.sleep(10)
    assert device.streams() == WIRED
    # A source without a picture would ask for the stream again.
    assert not [request for request in device.requests if request.at > quiet_from]
    assert not [request for request in device.requests if request.address == device.wired and request.password]


def no_packet_is_taken_for_one_of_the_other_link(obs: Obs) -> None:
    """The device goes on sending over the link that the source has left. Its
    packed sound has the length of a wired packet, and played as such it is noise
    at full volume. So is the other data that it sends to the sound port."""
    noise = random.Random(1)
    packed = b""
    while len(packed) != 768:  # and the block number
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


CASES = [unsaved_settings_stay, find_devices_keeps_the_wifi_stream, a_silent_device_is_searched,
         the_wifi_address_works_without_ident, no_packet_is_taken_for_one_of_the_other_link]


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
