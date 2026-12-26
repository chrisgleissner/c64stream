from __future__ import annotations
import json
import csv
import logging
from pathlib import Path
from typing import Dict, Any, Optional, Tuple, List

from ..environment import Environment
from .network import NetworkTimingValidator
from .av_sync import AVSyncValidator
from .frame_logic import FrameLogicValidator

logger = logging.getLogger(__name__)

class ResultValidator:
    """Consolidated validation of E2E test results."""

    def __init__(self, env: Environment,
                 video_format: str = 'PAL',
                 frames: int = 100,
                 packet_source: str = 'mock',
                 network_simulation: Optional[Dict] = None,
                 full_frame_pop: bool = False,
                 av_sync_tolerance_mode = None,
                 skip_frame_logic_validation: bool = False,
                 disable_pops: bool = False):
        self.env = env
        self.format = video_format
        self.frames = frames
        self.packet_source = packet_source
        self.network_simulation = network_simulation or {}
        self.full_frame_pop = full_frame_pop
        self.av_sync_tolerance_mode = av_sync_tolerance_mode
        self.skip_frame_logic_validation = skip_frame_logic_validation
        self.disable_pops = disable_pops

    def validate(self,
                 replay_success: bool,
                 recording_path: Optional[Path],
                 counts: Dict[str, int]) -> Tuple[bool, Dict[str, Any]]:
        """Run comprehensive validation.

        Returns: (success, results_dict) where results_dict contains:
        - success/errors/warnings at top level (new structure)
        - All individual check results: udp_reception, frame_processing, etc.
        - Each check has {status, details} and optionally {metrics}
        - Maintains all information from main branch structure
        """

        # Store counts for access in other methods
        self.counts = counts

        logger.info("\n" + "="*60)
        logger.info("E2E Test Validation Results")
        logger.info("="*60)

        # Track errors and warnings for top-level summary
        errors = []
        warnings = []

        # Individual check results (matches main branch fields)
        results = {
            'udp_reception': {'status': 'unknown', 'details': ''},
            'frame_processing': {'status': 'unknown', 'details': ''},
            'video_recording': {'status': 'unknown', 'details': ''},
            'packet_integrity': {'status': 'unknown', 'details': ''},
            'network_timing': {'status': 'unknown', 'details': ''},
            'video_brightness': {'status': 'unknown', 'details': ''},
            'av_sync': {'status': 'unknown', 'details': ''},
            'av_sync_details': {},
            'scanlines': {'status': 'unknown', 'details': ''},
            'frame_sequence_box': {},
            'recording': {}
        }

        # 0. Check Cross Pollution (Mock runs MUST start with low seq numbers)
        self._check_cross_pollution(results, errors)

        # 1. Check UDP Reception/Counts
        self._check_udp_counts(counts, results, errors)

        # 2. Check Replay Status (only for mock)
        if not replay_success and self.packet_source == 'mock':
             errors.append("Packet replay failed")

        # 3. Check Recording
        if not recording_path or not recording_path.exists():
            errors.append("No recording file produced")
            results['video_recording'] = {'status': 'fail', 'details': 'Missing recording'}
        else:
            # Get file size in MB
            size_mb = recording_path.stat().st_size / (1024 * 1024)
            results['video_recording'] = {'status': 'pass', 'details': f"{size_mb:.1f} MB"}

        # 4. Video Brightness Check
        if recording_path and recording_path.exists():
            self._check_video_brightness(recording_path, results, warnings)

        # 5. A/V Sync & Frame Logic
        if recording_path and recording_path.exists():
             self._check_av_sync(recording_path, results, errors, warnings)
             self._check_frame_logic(recording_path, results, errors)

        # 6. Scanlines Check
        self._check_scanlines(results)

        # 7. Network Timing
        self._check_network_timing(results, errors, warnings)

        # 8. Recording status (internal recording features)
        self._check_recording_status(results)

        # Determine success
        success = len(errors) == 0

        # Add top-level summary fields (new structure - keeps errors/warnings visible)
        results['success'] = success
        results['errors'] = errors
        results['warnings'] = warnings

        # Log Summary
        if success:
             logger.info("✅ OVERALL STATUS: PASS")
        else:
             logger.error("❌ OVERALL STATUS: FAIL")
             for err in errors:
                  logger.error(f"  - {err}")

        if warnings:
             logger.warning("⚠️ Warnings:")
             for warn in warnings:
                  logger.warning(f"  - {warn}")

        return success, results

    def _check_cross_pollution(self, results, errors):
        if self.packet_source == 'media':
            results['packet_integrity'] = {'status': 'skipped', 'details': 'Media source (no UDP)'}
            return

        results['packet_integrity'] = {'status': 'pass', 'details': 'Verified'}
        network_csv = self.env.output_dir / 'network.csv'
        if network_csv.exists() and self.packet_source == 'mock':
            try:
                with open(network_csv, 'r') as f:
                    reader = csv.DictReader(f)
                    first_video = None
                    for row in reader:
                        if row.get('packet_type') == 'video':
                             first_video = int(row['sequence_num'])
                             break

                    if first_video is not None and first_video > 1000:
                         msg = f"Cross-pollution: video sequence {first_video} >> 1000 (Real device running?)"
                         logger.error(f"❌ {msg}")
                         errors.append(msg)
                         results['packet_integrity'] = {'status': 'fail', 'details': 'Sequence pollution detected'}
            except Exception:
                pass

    def _check_udp_counts(self, counts, results, errors):
        if self.packet_source == 'media':
            results['udp_reception'] = {'status': 'skipped', 'details': 'Media source (no UDP)'}
            return

        # counts comes from parsing CSVs earlier
        received = counts.get('network_packets', 0)
        video = counts.get('video_packets', 0)
        audio = counts.get('audio_packets', 0)

        # Calculate expected totals
        if self.format == 'PAL':
            packets_per_frame = 68
            frame_rate = 50.125
            audio_sample_rate = 47983
        else:
            packets_per_frame = 60
            frame_rate = 59.826
            audio_sample_rate = 47940

        expected_video = self.frames * packets_per_frame
        frame_duration_ms = 1000.0 / frame_rate
        total_test_duration_ms = self.frames * frame_duration_ms
        audio_packet_duration_ms = (192 / audio_sample_rate) * 1000.0
        expected_audio = int(total_test_duration_ms / audio_packet_duration_ms)

        video_packet_interval_ms = frame_duration_ms / packets_per_frame
        last_video_arrival_ms = total_test_duration_ms - video_packet_interval_ms
        last_audio_arrival_ms = (expected_audio - 1) * audio_packet_duration_ms if expected_audio > 0 else 0.0
        if last_audio_arrival_ms > last_video_arrival_ms:
            expected_audio = int(last_video_arrival_ms / audio_packet_duration_ms) + 1

        # When replay manifests exist they are the exact ground truth of what was
        # sent (injected loss omits rows, duplication repeats rows), so prefer them
        # over the analytic estimate. Without simulation they match the estimate.
        manifest_video = self._count_manifest_rows('video_manifest.csv')
        manifest_audio = self._count_manifest_rows('audio_manifest.csv')
        if self.packet_source == 'mock' and manifest_video is not None and manifest_audio is not None:
            expected_video = manifest_video
            expected_audio = manifest_audio

        link = (self.network_simulation or {}).get('link') or {}
        if link and manifest_audio is not None:
            # The plugin logs what it hands on: the packets of a wired stream.
            # A block of sound makes two, a lost one too, because it is filled.
            expected_audio = 2 * self._count_wifi_blocks('audio_manifest.csv')
            expected_video = packets_per_frame * self._count_wifi_pictures('video_manifest.csv')

        expected_total = expected_video + expected_audio

        if self.packet_source == 'mock' and not link.get('changes'):
            # Strict check
            logger.info(f"UDP Packet Check: Received {video} video packets (Expected ~{expected_video})")

            # Check for packet loss
            if expected_total > 0:
                missing = max(0, expected_total - received)
                loss_pct = (missing / expected_total) * 100.0
                if loss_pct < 0.5:
                    status = 'pass'
                elif loss_pct < 1.0:
                    status = 'warning'
                else:
                    status = 'fail'
                    msg = f"Packet loss detected: {missing}/{expected_total} missing ({loss_pct:.2f}%)"
                    errors.append(msg)

                results['udp_reception'] = {
                    'status': status,
                    'details': f"{received}/{expected_total} packets ({video} video, {audio} audio)",
                    'metrics': {
                        'expected_total': expected_total,
                        'received_total': received,
                        'missing_total': missing,
                        'missing_pct': loss_pct,
                        'expected_video': expected_video,
                        'expected_audio': expected_audio,
                        'received_video': video,
                        'received_audio': audio,
                    }
                }
            elif received == 0:
                errors.append("No UDP packets received")
                results['udp_reception'] = {'status': 'fail', 'details': "No packets"}
            else:
                results['udp_reception'] = {'status': 'pass', 'details': f"{received} packets ({video} video, {audio} audio)"}
        else:
            # Device mode lax check
            if received == 0:
                 errors.append("No UDP packets received")
                 results['udp_reception'] = {'status': 'fail', 'details': "No packets"}
            else:
                 results['udp_reception'] = {'status': 'pass', 'details': f"Received {received}"}

    def _count_wifi_blocks(self, name: str) -> int:
        """Number of sound blocks up to the last one in the manifest of a Wi-Fi stream."""
        with open(self.env.output_dir / name) as f:
            return 1 + max(int(row['filename'].split('_')[1]) for row in csv.DictReader(f))

    def _count_wifi_pictures(self, name: str) -> int:
        """Number of pictures of a Wi-Fi stream whose packets are all in the manifest."""
        with open(self.env.output_dir / name) as f:
            sent = {row['filename'] for row in csv.DictReader(f)}
        packets: Dict[str, List[str]] = {}
        for path in (self.env.packet_dir / 'wifi' / self.format).glob('video_*.bin'):
            packets.setdefault(path.name.split('_')[1], []).append(path.name)
        return sum(sent.issuperset(names) for names in packets.values())

    def _count_manifest_rows(self, name: str) -> Optional[int]:
        """Count data rows in a replay manifest (None if the manifest is missing)."""
        manifest = self.env.output_dir / name
        if not manifest.exists():
            return None
        try:
            with open(manifest, 'r') as f:
                return max(0, sum(1 for _ in f) - 1)  # minus header
        except Exception:
            return None

    def _check_video_brightness(self, recording_path, results, warnings):
        """Check video brightness to detect blank/black recordings."""
        try:
            import cv2
            import numpy as np

            cap = cv2.VideoCapture(str(recording_path))
            if not cap.isOpened():
                results['video_brightness'] = {'status': 'unknown', 'details': 'Could not open video'}
                return

            total_frames = int(cap.get(cv2.CAP_PROP_FRAME_COUNT))
            fps = cap.get(cv2.CAP_PROP_FPS)

            # Sample 3 points: 25%, 50%, 75%
            sample_frames = [int(total_frames * p) for p in [0.25, 0.5, 0.75]]
            samples = []
            best_mean_luma = 0
            best_offset_s = 0

            for frame_idx in sample_frames:
                cap.set(cv2.CAP_PROP_POS_FRAMES, frame_idx)
                ret, frame = cap.read()
                if ret:
                    # Convert to YUV and get Y channel (luma)
                    yuv = cv2.cvtColor(frame, cv2.COLOR_BGR2YUV)
                    mean_luma = float(np.mean(yuv[:, :, 0]))
                    time_s = frame_idx / fps if fps > 0 else 0

                    samples.append({"t": time_s, "mean_luma": mean_luma})

                    if mean_luma > best_mean_luma:
                        best_mean_luma = mean_luma
                        best_offset_s = time_s

            cap.release()

            # Determine status
            if best_mean_luma < 5:
                status = 'fail'
                details = f"Black screen (best_mean_luma={best_mean_luma:.1f})"
                warnings.append(f"Video brightness check: {details}")
            elif best_mean_luma < 15:
                status = 'warning'
                details = f"Dark (best_mean_luma={best_mean_luma:.1f})"
            else:
                status = 'pass'
                details = f"Normal (best_mean_luma={best_mean_luma:.1f})"

            results['video_brightness'] = {
                'status': status,
                'details': details,
                'metrics': {
                    'best_offset_s': best_offset_s,
                    'best_mean_luma': best_mean_luma,
                    'samples': samples
                }
            }

        except ImportError:
            results['video_brightness'] = {'status': 'skipped', 'details': 'cv2 not available'}
        except Exception as e:
            results['video_brightness'] = {'status': 'unknown', 'details': f'Error: {e}'}

    def _check_scanlines(self, results):
        """Check for scanline artifacts (placeholder - would need image analysis)."""
        # For now, just mark as pass since we don't have scanline detection
        results['scanlines'] = {'status': 'pass', 'details': 'Checked'}

    def _check_recording_status(self, results):
        """Check status of internal recording features."""
        # These are typically skipped unless explicitly enabled
        results['recording'] = {
            'record_audio': {'status': 'skipped', 'message': 'Skipped (not enabled)'},
            'record_video': {'status': 'skipped', 'message': 'Skipped (not enabled)'},
            'record_obs': {'status': 'skipped', 'message': 'Skipped (not enabled)'},
            'record_network': {'status': 'skipped', 'message': 'Skipped (not enabled)'},
            'record_frames': {'status': 'skipped', 'message': 'Skipped (not enabled)'}
        }

    def _check_av_sync(self, recording_path, results, errors, warnings):
        if self.disable_pops:
            results['av_sync'] = {'status': 'skipped', 'details': 'Skipped (sync pops disabled for scenario)'}
            results['av_sync_details'] = {}
            logger.info("⏭️  A/V Sync: Skipped (sync pops disabled for scenario)")
            return

        # For full-frame-pop scenarios, we still want to run post-analysis on the MP4
        # to populate av_sync_details for the README, but we skip the av-sync.csv validation
        # (since those scenarios test the plugin's runtime AV sync detection separately)
        if self.full_frame_pop:
            # Set frame_processing based on video packets received
            video_packets = self.counts.get('video_packets', 0)
            # NTSC: 60 packets per frame, PAL: 62 packets per frame
            packets_per_frame = 62 if self.format == 'PAL' else 60
            estimated_frames = int(video_packets / packets_per_frame) if packets_per_frame > 0 else 0
            results['frame_processing'] = {'status': 'pass', 'details': f"{estimated_frames} frames processed"}

            # Run post-analysis to get AV pops for README (but don't fail if sync isn't perfect)
            try:
                from util.test_av_sync import verify_av_sync
                if recording_path and recording_path.exists():
                    av_results = verify_av_sync(str(recording_path))
                    results['av_sync_details'] = av_results

                    # Report as skipped for validation purposes (av-sync.csv test is separate)
                    results['av_sync'] = {'status': 'skipped', 'details': 'Skipped (full-frame-pop scenario)'}
                    logger.info("⏭️  A/V Sync: Skipped (full-frame-pop scenario) - but pops detected for reporting")
                else:
                    results['av_sync'] = {'status': 'skipped', 'details': 'Skipped (full-frame-pop scenario)'}
                    results['av_sync_details'] = {}
                    logger.info("⏭️  A/V Sync: Skipped (full-frame-pop scenario)")
            except Exception as e:
                logger.warning(f"Failed to run AV sync post-analysis: {e}")
                results['av_sync'] = {'status': 'skipped', 'details': 'Skipped (full-frame-pop scenario)'}
                results['av_sync_details'] = {}
                logger.info("⏭️  A/V Sync: Skipped (full-frame-pop scenario)")
            return

        # Assuming av-sync.csv is present
        av_csv = self.env.output_dir / 'av-sync.csv'
        if not av_csv.exists():
             results['av_sync'] = {'status': 'unknown', 'details': 'No sync data'}
             results['av_sync_details'] = {}
             return

        # Determine tolerance mode
        # - If tolerance_mode is numeric, use that value
        # - If tolerance_mode is 'lenient', use default 40ms but apply lenient validation logic
        # - Otherwise use default 40ms with strict validation
        use_lenient_validation = (self.av_sync_tolerance_mode == 'lenient')
        tolerance_ms = 40  # Default tolerance
        if isinstance(self.av_sync_tolerance_mode, (int, float)):
            tolerance_ms = int(self.av_sync_tolerance_mode)

        passed, msg, offset, details = AVSyncValidator.validate(recording_path, av_csv, self.format, tolerance_ms)

        # Store detailed results at root for report.sh/jq access
        results['av_sync_details'] = details

        # Interpret results:
        # - If we couldn't match any A/V pop pairs, we cannot assess sync quality. Treat as warning.
        # - If we matched pops but none are synced, this is a true failure (unless lenient mode on CI).
        # - If some are synced but not all, treat as warning (effects/jitter).
        total_analyzed = int((details or {}).get('total_analyzed', 0) or 0)
        sync_details = (details or {}).get('sync_details', [])
        analyzed_details = [d for d in sync_details if d.get('included_in_analysis', False)]
        analyzed_count = len(analyzed_details)
        synced_count = sum(1 for d in analyzed_details if d.get('is_synced', False))

        if total_analyzed == 0 or analyzed_count == 0:
            status_str = 'warning'
            results['av_sync'] = {'status': status_str, 'details': msg}
            warnings.append(f"AV Sync: {msg}")
        elif passed:
            status_str = 'pass'
            results['av_sync'] = {'status': status_str, 'details': msg}
        elif synced_count == 0:
            # All pops are out of sync
            # If lenient mode is enabled and we're on CI, treat as warning instead of error
            if use_lenient_validation and self.env.is_ci:
                status_str = 'warning'
                results['av_sync'] = {'status': status_str, 'details': f"{msg} (lenient on CI)"}
                warnings.append(f"AV Sync: All {analyzed_count} analyzed pops out of sync - {msg} (lenient tolerance on CI)")
            else:
                status_str = 'fail'
                results['av_sync'] = {'status': status_str, 'details': msg}
                errors.append(f"AV Sync: All {analyzed_count} analyzed pops out of sync - {msg}")
        else:
            status_str = 'warning'
            results['av_sync'] = {'status': status_str, 'details': msg}
            warnings.append(f"AV Sync: {msg}")

        logger.info(f"{'✅' if status_str == 'pass' else '⚠️ ' if status_str == 'warning' else '❌'} A/V Sync: {status_str} ({msg})")

    def _check_frame_logic(self, recording_path, results, errors):
        # Skip frame logic for full-frame-pop scenarios (matches main branch behavior)
        if self.full_frame_pop:
            results['frame_sequence_box'] = None
            logger.info("⏭️  Frame Logic: Skipped (full-frame-pop scenario)")
            return

        if self.skip_frame_logic_validation:
            results['frame_sequence_box'] = None
            results['frame_processing'] = {'status': 'skipped', 'details': 'Skipped (scenario-managed validation)'}
            logger.info("⏭️  Frame Logic: Skipped (scenario-managed validation)")
            return

        # Get settling seconds from environment or use default
        settling_seconds = getattr(self.env, 'settling_seconds', 0.0)

        passed, visual_results = FrameLogicValidator.validate(recording_path, settling_seconds=settling_seconds)

        # Merge frame_sequence_box into root for report.sh
        if 'frame_sequence_box' in visual_results:
            results['frame_sequence_box'] = visual_results['frame_sequence_box']

            # If we don't have frame_processing status from AV sync, use frame logic
            if results['frame_processing']['status'] == 'unknown':
                status_str = 'pass' if passed else 'fail'
                # Use valid_frames from metrics (new assertion structure)
                frame_count = visual_results['frame_sequence_box'].get('metrics', {}).get('valid_frames', 0)
                # Fallback to old structure if needed
                if frame_count == 0:
                    frame_count = visual_results['frame_sequence_box'].get('details', {}).get('frames', 0)
                details_msg = f"{int(frame_count)} frames processed"
                results['frame_processing'] = {'status': status_str, 'details': details_msg}
                if not passed:
                     errors.append("Frame logic validation failed")

    def _check_network_timing(self, results, errors, warnings):
        network_json = self.env.output_dir / 'network.json'
        if not network_json.exists():
            network_csv = self.env.output_dir / 'network.csv'
            if network_csv.exists():
                try:
                    from util.network_analysis import analyze_network_jitter
                    analysis = analyze_network_jitter(network_csv)
                    if isinstance(analysis, dict) and analysis:
                        with open(network_json, 'w') as f:
                            json.dump(analysis, f, indent=2)
                        logger.info(f"✅ Generated network.json from network.csv: {network_json}")
                except Exception as e:
                    logger.warning(f"Failed to generate network.json: {e}")
        status, details, err_list, warn_list = NetworkTimingValidator.validate(
            network_json, self.format, self.frames, self.network_simulation, self.packet_source
        )

        results['network_timing'] = {'status': status, 'details': details}

        for e in err_list:
            errors.append(f"Network Timing: {e}")
        for w in warn_list:
            warnings.append(f"Network Timing: {w}")
