"""Streams of a mock device that can be reached over Ethernet and Wi-Fi.

A scenario describes the links with network_simulation.link:

  link:
    ethernet: false            # whether the cable is plugged in at the start
    discoverable: false        # discovery does not find the Wi-Fi address (default: true)
    channel_mode: mono         # sound over Wi-Fi: mono or stereo (default)
    sample_rate: 24000         # sound over Wi-Fi: 48000 (default) or 24000
    changes:                   # what happens to the cable during the run
      - {at_ms: 5000, ethernet: true}

The C64 keeps running while a link changes, so a stream that starts later goes
on where the C64 is by then.
"""
from __future__ import annotations

import logging
import socket
import subprocess
import threading
import time
from pathlib import Path
from typing import Any

from ..environment import Environment
from .replayer import PacketReplayer
from .server import MockC64UServer

logger = logging.getLogger(__name__)

WIFI_HOST = "127.0.0.2"  # the sender address of the Wi-Fi stream


def build_wifi_packets(env: Environment, video_format: str, link: dict[str, Any], audio_set: str = "") -> Path:
    """Turns the wired test packets into those of a Wi-Fi stream."""
    source = env.test_dir / "util" / "wifi_packets.c"
    tool = env.test_dir / ".e2e-tools" / "wifi_packets"
    tool.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["gcc", "-O2", "-o", str(tool), str(source)], check=True)

    output = env.packet_dir / "wifi" / video_format
    output.mkdir(parents=True, exist_ok=True)
    for old in output.glob("*.bin"):
        old.unlink()
    audio = env.packet_dir / (f"audio_{audio_set}" if audio_set else "audio") / video_format
    options = ["mono"] if link.get("channel_mode") == "mono" else []
    options += ["half_rate"] if int(link.get("sample_rate", 48000)) == 24000 else []
    result = subprocess.run([str(tool), str(env.packet_dir / "video" / video_format), str(audio), str(output),
                             "272" if video_format == "PAL" else "240", *options],
                            check=True, capture_output=True, text=True)
    logger.info("📶 Wi-Fi packets: %s", result.stdout.strip())
    return output


class LinkStreams:
    """Sends the packets of both links for as long as the C64 runs. A packet
    leaves only while the mock server has a receiver for its stream."""

    def __init__(self, env: Environment, server: MockC64UServer, video_format: str, frames: int,
                 network_simulation: dict[str, Any]):
        self.env = env
        self.server = server
        self.format = video_format
        self.simulation = dict(network_simulation)
        self.link = self.simulation["link"]
        self.frame_us = 1e6 / (50.125 if video_format == "PAL" else 59.826)
        self.duration_s = frames * self.frame_us / 1e6
        audio_set = str(self.simulation.get("audio_packet_set", "") or "").strip()
        wifi_dir = build_wifi_packets(env, video_format, self.link, audio_set)
        self.timelines = {"wifi": self._wifi_timeline(wifi_dir)}
        if self.link.get("ethernet") or self.link.get("changes"):
            self.timelines["ethernet"] = self._wired_timeline(audio_set)
        self.sent: dict[str, list[dict[str, Any]]] = {link: [] for link in self.timelines}

    def _wired_timeline(self, audio_set: str) -> list[dict[str, Any]]:
        audio_dir = self.env.packet_dir / (f"audio_{audio_set}" if audio_set else "audio") / self.format
        interval_us = {"video": self.frame_us / (68 if self.format == "PAL" else 60),
                       "audio": 4001.417 if self.format == "PAL" else 4005.006}
        files = [("video", path) for path in sorted((self.env.packet_dir / "video" / self.format).glob("*.bin"))]
        audio = [("audio", path) for path in sorted(audio_dir.glob("*.bin"))]
        return self._finish([{"time_us": i * interval_us[kind], "type": kind, "file": path}
                             for paths in (files, audio) for i, (kind, path) in enumerate(paths)])

    def _wifi_timeline(self, directory: Path) -> list[dict[str, Any]]:
        events = []
        block_us = 2 * (4001.417 if self.format == "PAL" else 4005.006)
        for path in sorted(directory.glob("*.bin")):
            # A picture or a block leaves when it is complete, its packets close together.
            # The device sends the first one about 100 ms ahead of the others.
            kind, number, packet = path.stem.split("_")
            events.append({"time_us": (int(number) + 1) * (self.frame_us if kind == "video" else block_us)
                           + (100_000 if int(number) else 0) + int(packet) * 300, "type": kind, "file": path})
        return self._finish(events)

    def _finish(self, events: list[dict[str, Any]]) -> list[dict[str, Any]]:
        """Applies the loss of the scenario and loads the packets."""
        events.sort(key=lambda event: event["time_us"])
        PacketReplayer(self.env, self.format, self.simulation)._apply_simulation(events)
        for event in events:
            event["data"] = event["file"].read_bytes()
        return events

    def _send(self, link: str, started_at: float) -> None:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
            sender.bind((WIFI_HOST if link == "wifi" else "127.0.0.1", 0))
            opened = {}
            for event in self.timelines[link]:
                due = started_at + event["time_us"] / 1e6
                while (wait := due - time.monotonic()) > 0:
                    time.sleep(wait)
                receiver = self.server.receivers.get((link, event["type"]))
                if receiver != opened.get(event["type"]):
                    opened[event["type"]] = receiver
                    if receiver:
                        sender.sendto(b"\0\0", receiver)  # the device opens every stream like this
                if receiver:
                    sender.sendto(event["data"], receiver)
                    self.sent[link].append(event)

    def run(self) -> bool:
        started_at = time.monotonic()
        threads = [threading.Thread(target=self._send, args=(link, started_at), name=f"mock-{link}", daemon=True)
                   for link in self.timelines]
        for thread in threads:
            thread.start()
        for change in sorted(self.link.get("changes", []) or [], key=lambda change: change["at_ms"]):
            time.sleep(max(0.0, started_at + change["at_ms"] / 1000 - time.monotonic()))
            self.server.set_ethernet(bool(change["ethernet"]))
        for thread in threads:
            thread.join(timeout=self.duration_s + 10)
        # A device that is switched off, so that the end of the packets does not
        # look like a broken link.
        self.server.stop()
        for link, events in self.sent.items():
            logger.info("📶 The mock sent %d packets over %s", len(events), link)
        if not self.link.get("changes"):
            replayer = PacketReplayer(self.env, self.format)
            for kind in ("video", "audio"):
                replayer._write_manifest(self.env.output_dir / f"{kind}_manifest.csv",
                                         [event for event in self.sent["wifi"] if event["type"] == kind])
        return any(self.sent.values())
