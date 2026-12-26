from __future__ import annotations
import os
import time
import logging
import sys
import shutil
import csv
import json
import threading
import urllib.request
from pathlib import Path
from typing import Optional, Dict

# Import Framework Components
from .environment import Environment
from .xvfb import XvfbController
from .obs.config import OBSConfigManager
from .obs.logs import OBSLogManager
from .obs.process import OBSProcessManager
from .obs.websocket import OBSWebsocketClient, WEBSOCKET_AVAILABLE
from .c64u_mock.server import MockC64UServer
from .c64u_mock.replayer import PacketReplayer
from .c64u_mock.link_streams import LinkStreams, WIFI_HOST
from .device_registry import seed_devices, remove_devices
from .monitoring.resources import ResourceManager
from .validation.recording import RecordingValidator
from .validation.results import ResultValidator
from .validation.network import NetworkTimingValidator # Import purely for logging/checking? ResultValidator uses it.
try:
    from util.network_analysis import analyze_network_jitter
    from util.constants import MEDIA_PREAMBLE_DURATION_S
except ImportError:
    # Fallback to absolute if needed (should not be needed if e2e.py adds tests/e2e to path)
    from util.network_analysis import analyze_network_jitter
    from util.constants import MEDIA_PREAMBLE_DURATION_S

logger = logging.getLogger(__name__)

class E2EOrchestrator:
    """Orchestrates the complete E2E test pipeline."""

    def __init__(self,
                 test_dir: Path,
                 output_dir: Optional[str] = None,
                 video_format: str = 'PAL',
                 frames: int = 180,
                 udp_replay_path: Optional[str] = None,
                 packet_source: str = 'mock',
                 scenario_overrides: Optional[Path] = None,
                 network_simulation: Optional[Dict] = None,
                 obs_start_recording: bool = True,
                 enable_websocket: bool = False,
                 enable_resource_monitoring: bool = False,
                 monitor_resource_interval_ms: int = 200,
                 control_port: int = 6400,
                 csv_max_rows: Optional[int] = None,
                 verbose: bool = False,
                 full_frame_pop: bool = False,
                 av_sync_tolerance_mode = None,
                 skip_frame_logic_validation: bool = False,
                 disable_pops: bool = False,
                 cleanup_device_host: Optional[str] = None,
                 wait_for_script_completion: bool = False,
                 script_completion_timeout_s: float = 30.0,
                 mock_rest_enabled: bool = False,
                 mock_rest_port: Optional[int] = None,
                 extra_mock_control_ports: Optional[list] = None,
                 device_registry: Optional[list] = None,
                 mock_devices: Optional[list] = None):

        # 1. Environment Setup
        self.env = Environment(test_dir, output_dir, csv_max_rows=csv_max_rows)
        self.format = video_format
        self.frames = frames
        self.av_sync_tolerance_mode = av_sync_tolerance_mode
        self.udp_replay_path = Path(udp_replay_path) if udp_replay_path else (self.env.test_dir / 'util' / 'udp_replay')
        self.packet_source = packet_source
        self.scenario_overrides = scenario_overrides
        self.network_simulation = network_simulation or {}
        self.obs_start_recording = obs_start_recording
        self.enable_websocket = enable_websocket
        self.enable_resource_monitoring = enable_resource_monitoring
        self.monitor_resource_interval_ms = monitor_resource_interval_ms
        self.verbose = verbose
        self.full_frame_pop = full_frame_pop
        self.skip_frame_logic_validation = skip_frame_logic_validation
        self.disable_pops = disable_pops
        self.cleanup_device_host = cleanup_device_host
        self.wait_for_script_completion = wait_for_script_completion
        self.script_completion_timeout_s = script_completion_timeout_s
        self.mock_rest_enabled = mock_rest_enabled
        self.mock_rest_port = mock_rest_port
        self.extra_mock_control_ports = extra_mock_control_ports or []
        self.device_registry = device_registry or []
        self.mock_devices = mock_devices or []
        self.extra_mock_servers: list = []
        self._seeded_device_paths: list = []

        # 2. Components
        # Use display from environment if set, otherwise default to :99
        display = os.environ.get('DISPLAY', ':99')
        self.xvfb = XvfbController(self.env, display=display)
        self.obs_config = OBSConfigManager(self.env)
        self.obs_logs = OBSLogManager(self.env)
        self.obs_process = OBSProcessManager(self.env, self.obs_logs)
        self.obs_ws = OBSWebsocketClient(self.env, enabled=enable_websocket)
        # REST is served on port 80 (real hardware has no configurable REST
        # port), so only enable it when a scenario explicitly asks for it --
        # binding port 80 needs elevated privileges (fine in CI's root
        # container; needs sudo/setcap for a manual local run).
        mock_rest_port = mock_rest_port if mock_rest_port is not None else (80 if mock_rest_enabled else None)
        self.mock_server = (MockC64UServer(self.env, control_port=control_port, rest_port=mock_rest_port,
                                           devices=self.mock_devices)
                            if packet_source == 'mock' else None)
        if self.mock_server:
            self.mock_server.reject_runtime_palette = bool(self.network_simulation.get('reject_runtime_palette'))
        self.replayer = PacketReplayer(self.env, video_format, self.network_simulation) if packet_source == 'mock' else None
        self.link_streams: Optional[LinkStreams] = None
        self.resource_monitor = ResourceManager(self.env, pid=0, interval_ms=monitor_resource_interval_ms) # PID set later
        self.recording_validator = RecordingValidator(self.env)

        # Results
        self.results = {}

    def _configure_mock_device_palette(self) -> None:
        """Follow device palette scenarios: the mock's Palette Definition
        setting, its /Flash/data files (from data/palettes) and setting changes
        at given times on the replay timeline."""
        sim = self.network_simulation
        palettes_dir = Path(__file__).resolve().parents[3] / 'data' / 'palettes'
        # Topology devices may carry their own palette setting and files
        # (device keys palette_setting and palette_files).
        topology = {str(d["id"]): d for d in self.mock_server.devices_by_host.values()}
        for device in topology.values():
            if 'palette_files' in device:
                device['palette_file_data'] = {f'{name}.vpl': (palettes_dir / f'{name}.vpl').read_bytes()
                                               for name in device['palette_files']}
        uses_device_palettes = any('palette_setting' in d for d in topology.values())
        if 'device_palette_setting' not in sim and not uses_device_palettes:
            return
        files = {f'{name}.vpl': (palettes_dir / f'{name}.vpl').read_bytes()
                 for name in sim.get('device_palette_files', [])}
        if not self.mock_server.enable_palette_files(files):
            raise RuntimeError("Failed to start the mock FTP server (port 21)")
        if 'device_palette_setting' in sim:
            self.mock_server.set_palette_setting(str(sim['device_palette_setting'] or ''))
        actions = []
        for change in sim.get('device_palette_setting_changes', []):
            name = str(change.get('name') or '')
            actions.append((float(change['at_ms']) / 1000.0,
                            lambda name=name: self.mock_server.set_palette_setting(name)))
        if self.replayer:
            self.replayer.scheduled_actions = actions

    def _check_mock_device_palette(self) -> None:
        expected = self.network_simulation.get('expected_palette_downloads')
        if expected is None or not self.mock_server or not self.mock_server.ftp_server:
            return
        downloaded = list(self.mock_server.ftp_server.retrievals)
        logger.info(f"🎨 Palette setting requests: {self.mock_server.palette_setting_requests}, "
                    f"FTP downloads: {downloaded}")
        # Every expected file is downloaded, and nothing else. The worker
        # downloads a cached file again on every 10th check (content recheck),
        # so the count depends on the run length.
        if set(downloaded) != set(expected):
            raise RuntimeError(f"Expected palette downloads of {sorted(set(expected))}, got {downloaded}")

    def run(self) -> bool:
        """Execute the test scenario."""
        logger.info(f"🚀 Starting E2E Test: {self.format}, {self.frames} frames")

        try:
            # 1. Prepare Environment
            self.env.prepare()
            self._cleanup_disabled_pop_device_state()

            # 1b. Seed device registry (if the scenario pre-registers devices,
            # e.g. for a device-switch test) before the plugin ever reads it.
            if self.device_registry:
                self._seeded_device_paths = seed_devices(self.device_registry)

            # 2. Configure OBS
            # Copy E2E properties (record_av_sync=true by default in properties_e2e_*.ini)
            # Scenarios can override via their overrides/plugins/c64stream/data/properties.ini
            if not self.obs_config.copy_e2e_properties():
                raise RuntimeError("Failed to setup plugin properties")

            profile = self.obs_config.create_obs_profile(self.format, self.scenario_overrides)
            if self.obs_ws.enabled:
                self.obs_config.write_websocket_config(self.obs_ws.port, self.obs_ws.password)

            # 3. Start Xvfb
            self.xvfb.start()

            # 4. Start Mock Server (if applicable)
            if self.mock_server:
                link = self.network_simulation.get('link')
                if link:
                    self.mock_server.enable_links(bool(link.get('ethernet', True)), WIFI_HOST,
                                                  bool(link.get('discoverable', True)))
                    self.link_streams = LinkStreams(self.env, self.mock_server, self.format, self.frames,
                                                    self.network_simulation)
                self.mock_server.start()
                self._configure_mock_device_palette()
                self._start_mock_topology_streams()
            for port in self.extra_mock_control_ports:
                extra_mock = MockC64UServer(self.env, control_port=port)
                extra_mock.start()
                self.extra_mock_servers.append(extra_mock)

            # 5. Start OBS
            # Before the test OBS starts, a listener on the WebSocket port is
            # another OBS (on a developer machine, the user's own). Requests
            # such as StopRecord and Exit must never reach it.
            if self.obs_ws.enabled and self.obs_ws.port_in_use():
                logger.warning("⚠️ Another OBS already serves the WebSocket port; "
                               "WebSocket control is disabled for this run")
                self.obs_ws.enabled = False
            # Note: OBS process start needs to be robust
            if not self.obs_process.start(profile_name=profile.name, start_recording=self.obs_start_recording):
                raise RuntimeError("Failed to start OBS")

            # Update PID for resource monitor
            if self.obs_process.process:
                 self.resource_monitor.pid = self.obs_process.process.pid
                 if self.enable_resource_monitoring:
                      self.resource_monitor.start()

            # 6. WebSocket Setup (Optional)
            if self.enable_websocket:
                self.obs_ws.wait_for_server()

            # 7. Start Packet Flow
            replay_success = False

            if self.packet_source == 'mock' and self.mock_server and self.replayer:
                logger.info("⏳ Waiting for plugin to request streaming...")
                if self.mock_devices:
                    # Topology mocks replay themselves only when an address
                    # that supports UDP streaming has received both commands.
                    replay_success = self.mock_server.wait_for_trigger(timeout=30)
                elif self.link_streams:
                    replay_success = self.mock_server.wait_for_trigger(timeout=30) and self.link_streams.run()
                elif self.mock_server.wait_for_trigger(timeout=30) or (self.env.is_ci and self.obs_logs.wait_for_initialization(10)):
                    # Get ports from mock server or fallback to defaults
                    vid_dest = self.mock_server.video_dest or ("127.0.0.1", 21000)
                    aud_dest = self.mock_server.audio_dest or ("127.0.0.1", 21001)

                    # Log readiness check (simplified, replayer doesn't wait strictly unless we tell it)
                    logger.info("▶️ Starting Packet Replay...")
                    replay_success = self.replayer.replay(self.udp_replay_path, vid_dest, aud_dest)
                else:
                    logger.error("❌ Timeout waiting for streaming request")

            elif self.packet_source == 'device':
                logger.info("📡 Device mode: Waiting for external packets...")
                # In device mode, we just wait for the duration
                frame_rate = 50.125 if self.format == 'PAL' else 59.826
                duration = self.frames / frame_rate
                time.sleep(duration + 5) # Safety buffer
                replay_success = True
            elif self.packet_source == 'media':
                logger.info("🎞️ Media mode: Waiting for OBS media playback...")
                frame_rate = 50.125 if self.format == 'PAL' else 59.826
                duration = self.frames / frame_rate
                # Media files have a preamble, so wait for preamble + content + buffer
                time.sleep(MEDIA_PREAMBLE_DURATION_S + duration + 2)
                replay_success = True

            # 8. Post-Run Wait (Allow flushing)
            time.sleep(2.0)

            expected_palette_requests = self.network_simulation.get('expected_palette_requests')
            if expected_palette_requests is not None and self.mock_server:
                actual = [requested for stream_id, requested in self.mock_server.rest_stream_starts if stream_id == 0]
                expected = list(expected_palette_requests)
                if actual[:len(expected)] != expected:
                    raise RuntimeError(f"Expected video palette requests {expected}, got {actual}")

            self._check_mock_device_palette()

            if self.wait_for_script_completion:
                self.obs_logs.wait_for_script_completion(
                    timeout=self.script_completion_timeout_s,
                    start_time=self.obs_process._start_time,
                )

            # 9. Stop Recording/OBS
            # If we used websocket to start recording (not yet implemented in start_obs but flag checks it)
            # obs_process auto-starts recording via --startrecording argument? Yes.

            self.resource_monitor.stop()
            if self.enable_websocket and self.obs_ws.enabled:
                self.obs_ws.stop_recording()
                time.sleep(2.0)
                self.obs_ws.request_exit()
                time.sleep(2.0)
            self.obs_process.stop()
            if self.mock_server:
                self.mock_server.stop()
            self.xvfb.stop()

            # 10. Collect Outputs
            log_path = self.obs_logs.collect_latest_log(self.obs_process._start_time)
            recording_path = self.recording_validator.check_recording_output()

            # 11. Validate
            # Find and process CSVs from the session folder
            counts = self._process_csvs()

            validator = ResultValidator(
                self.env,
                self.format,
                self.frames,
                self.packet_source,
                self.network_simulation,
                self.full_frame_pop,
                self.av_sync_tolerance_mode,
                self.skip_frame_logic_validation,
                self.disable_pops,
            )
            success, results = validator.validate(replay_success, recording_path, counts)

            # Save validation results for report generation
            if self.env.output_dir:
                try:
                    with open(self.env.output_dir / 'validation_results.json', 'w') as f:
                        json.dump(results, f, indent=4, default=str)
                except Exception as e:
                    logger.warning(f"Failed to save validation_results.json: {e}")

            return success

        except Exception as e:
            logger.error(f"❌ Test Failed: {e}", exc_info=self.verbose)
            import traceback
            traceback.print_exc()
            return False
        finally:
            # Ensure cleanup happens even on error
            try:
                if self.enable_resource_monitoring: self.resource_monitor.stop()
                if self.enable_websocket and self.obs_ws.enabled:
                    self.obs_ws.stop_recording()
                    time.sleep(2.0)
                    self.obs_ws.request_exit()
                    time.sleep(2.0)
                self.obs_process.stop()
                if self.mock_server: self.mock_server.stop()
                for extra_mock in self.extra_mock_servers:
                    extra_mock.stop()
                self.xvfb.stop()
                self._cleanup_disabled_pop_device_state()
            except Exception:
                pass

            if self._seeded_device_paths:
                remove_devices(self._seeded_device_paths)

            self.obs_config.restore_backup()

    def _start_mock_topology_streams(self) -> None:
        """Replay a device-specific pattern whenever a topology mock accepts
        both stream-start commands on a streaming-capable address."""
        if not self.mock_devices or not self.mock_server:
            return
        from util.generate_packets import generate_packets

        replayers: dict[str, PacketReplayer] = {}
        for device in self.mock_devices:
            device_id = str(device["id"])
            packet_dir = self.env.output_dir / f"mock-packets-{device_id}"
            generate_packets(packet_dir, num_frames=int(device.get("frames", 300)), formats=[self.format],
                             pattern=str(device.get("pattern", "diagonal")), disable_pops=True)
            simulation = dict(self.network_simulation)
            if device.get("stream_palette"):
                # Firmware that reports its palette in the stream: the first
                # palette packet shortly after the start, then every second.
                simulation.update({"runtime_palette_vpl": device["stream_palette"],
                                   "runtime_palette_delay_ms": 100, "runtime_palette_repeat_ms": 1000})
            replayers[device_id] = PacketReplayer(
                self.env, self.format, simulation, packet_dir=packet_dir, lead_time_s=0.1
            )

        # Like real hardware, a device streams one stream at a time. A stop
        # ends the replay running for it, unless a start follows within
        # STOP_GRACE_S: the legacy protocol sends stop+start for every start,
        # and a real device restarts its stream instantly, whereas preparing a
        # new replay takes longer than the plugin's one-second start retry.
        STOP_GRACE_S = 0.4
        active: dict[str, threading.Event] = {}
        pending_stops: dict[str, float] = {}
        # The mock serves each control connection on its own thread, so the
        # stop half of a stop+start pair can be processed just after the
        # start. A stop that close to a start, in either order, is a restart.
        last_start: dict[str, float] = {}

        def end_stream(device_id: str) -> None:
            event = active.pop(device_id, None)
            if event is not None:
                logger.info("⏹️ Mock %s stops streaming", device_id)
                event.set()

        def drain_stops() -> None:
            while True:
                try:
                    pending_stops[self.mock_server.stream_stops.get_nowait()] = time.monotonic()
                except Exception:
                    break

        def serve_stream_requests() -> None:
            while self.mock_server and self.mock_server.running:
                drain_stops()
                now = time.monotonic()
                for device_id, stopped_at in list(pending_stops.items()):
                    if now - stopped_at >= STOP_GRACE_S:
                        pending_stops.pop(device_id, None)
                        if abs(stopped_at - last_start.get(device_id, -1e9)) >= STOP_GRACE_S:
                            end_stream(device_id)
                try:
                    device, video_dest, audio_dest, source_host = self.mock_server.stream_requests.get(timeout=0.05)
                except Exception:
                    continue
                # A stop sent just before this start must not end it later.
                drain_stops()
                device_id = str(device["id"])
                replayer = replayers.get(device_id)
                if not replayer:
                    continue
                pending_stops.pop(device_id, None)
                last_start[device_id] = time.monotonic()
                running = active.get(device_id)
                if running is not None and not running.is_set():
                    continue  # restarted in place: the running stream continues
                cancel = threading.Event()
                active[device_id] = cancel
                logger.info("▶️ Replaying %s pattern from mock %s", device.get("pattern"), device_id)

                def run(replayer=replayer, cancel=cancel, device_id=device_id, args=(
                        self.udp_replay_path, video_dest, audio_dest, source_host)) -> None:
                    try:
                        replayer.replay(*args, cancel)
                    finally:
                        # A finished replay is a stopped stream; the next
                        # start begins a new one.
                        if active.get(device_id) is cancel:
                            active.pop(device_id, None)

                threading.Thread(target=run, daemon=True).start()

        threading.Thread(target=serve_stream_requests, name="mock-topology-streams", daemon=True).start()

    def _cleanup_disabled_pop_device_state(self) -> None:
        """Stop stale A/V pop generators when a real-device scenario disables pops."""
        if self.packet_source != 'device' or not self.disable_pops:
            return

        host = self.cleanup_device_host or 'c64u'
        logger.info("🧹 Resetting real C64 device to clear stale A/V pop generator state")

        for endpoint in (
            "/v1/streams/video:stop",
            "/v1/streams/audio:stop",
            "/v1/streams/debug:stop",
            "/v1/machine:reset",
        ):
            url = f"http://{host}{endpoint}"
            req = urllib.request.Request(url, method="PUT")
            try:
                with urllib.request.urlopen(req, timeout=2.0):
                    pass
            except Exception as exc:
                logger.debug("Device cleanup request failed for %s: %s", endpoint, exc)

        time.sleep(1.0)

    def _process_csvs(self) -> Dict[str, int]:
        """Find session folder, process network.csv, and return counts."""
        counts = {'network_packets': 0, 'video_packets': 0, 'audio_packets': 0}

        try:
            # Look for CSVs in multiple locations
            # 1. Plugin default location (Documents/obs-studio/c64stream/recordings)
            # 2. Output directory (if configured to write there)

            candidates = []

            # Check default plugin location
            plugin_recordings_base = Path.home() / 'Documents' / 'obs-studio' / 'c64stream' / 'recordings'
            if plugin_recordings_base.exists():
                session_folders = [f for f in plugin_recordings_base.glob('session_*') if f.is_dir()]
                for session in session_folders:
                     candidate = session / 'network.csv'
                     if candidate.exists():
                         candidates.append(candidate)

            # Check output directory
            candidates.extend(list(self.env.output_dir.glob('**/network.csv')))

            if not candidates:
                logger.warning("⚠️ No network.csv found in default location or output directory")
                return counts

            # Pick the most recent one
            candidates.sort(key=lambda p: p.stat().st_mtime, reverse=True)
            network_csv = candidates[0]
            logger.info(f"📁 Processing CSV from: {network_csv}")

            # Also copy obs.csv and av-sync.csv if present in the same folder
            session_dir = network_csv.parent
            for other_csv in ['obs.csv', 'av-sync.csv']:
                src = session_dir / other_csv
                if src.exists():
                    shutil.copy2(src, self.env.output_dir / other_csv)

            # Destination in main output dir
            dest_csv = self.env.output_dir / 'network.csv'

            # Process (copy & truncate & count)
            packet_count = 0
            video_count = 0
            audio_count = 0

            # First, perform analysis on the ORIGINAL full CSV before truncation/copying
            # This generates network.json which is needed for logging and validation
            try:
                analysis = analyze_network_jitter(network_csv)
                if analysis:
                    with open(self.env.output_dir / 'network.json', 'w') as f_json:
                        json.dump(analysis, f_json, indent=2)
                    logger.info(f"✅ Saved network analysis to: {self.env.output_dir / 'network.json'}")
            except Exception as e:
                logger.error(f"❌ Failed to analyze network jitter: {e}")

            if network_csv != dest_csv: # Avoid self-overwrite if paths match
                with open(network_csv, 'r', errors='replace') as f_in, \
                     open(dest_csv, 'w', newline='') as f_out:

                    reader = csv.DictReader(f_in)
                    if reader.fieldnames:
                        writer = csv.DictWriter(f_out, fieldnames=reader.fieldnames)
                        writer.writeheader()

                        row_idx = 0
                        max_rows = self.env.csv_max_rows or 0

                        for row in reader:
                            # Count packets
                            packet_count += 1
                            if row.get('packet_type') == 'video':
                                video_count += 1
                            elif row.get('packet_type') == 'audio':
                                audio_count += 1

                            # Write if within limit or unlimited
                            if max_rows == 0 or row_idx < max_rows:
                                writer.writerow(row)

                            row_idx += 1

            counts['network_packets'] = packet_count
            counts['video_packets'] = video_count
            counts['audio_packets'] = audio_count
            logger.info(f"📊 Processed network.csv: {packet_count} packets (Recv)")

        except Exception as e:
            logger.error(f"❌ Failed to process CSVs: {e}")

        return counts

if __name__ == "__main__":
    # Basic CLI for testing orchestrator directly
    logging.basicConfig(level=logging.INFO)
    orchestrator = E2EOrchestrator(Path("tests/e2e"))
    orchestrator.run()
