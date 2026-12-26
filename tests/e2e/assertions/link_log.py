"""
Link Log Assertion

Compares the links that the plugin reports in obs_log.txt with the ones that
the scenario expects, e.g. "Ethernet, Wi-Fi, Ethernet" after a cable was
pulled and plugged in again.
"""

import re
from pathlib import Path
from typing import Any, Optional

from .base import AssertionResult, AssertionStatus, EffectAssertion
from .config import PresetConfig


class LinkLogAssertion(EffectAssertion):
    """Validate which links carried the stream, and in which order."""

    def __init__(self, thresholds: Optional[dict[str, float]] = None):
        super().__init__("Link Log", {"expected": "", "lossless": False, **(thresholds or {})})

    def verify(
        self, mp4_path: Path, properties: dict[str, Any], preset: PresetConfig, verbose: bool = False
    ) -> AssertionResult:
        obs_log_path = mp4_path.parent / "obs_log.txt"
        if not obs_log_path.exists():
            return AssertionResult(
                status=AssertionStatus.FAIL,
                name=self.name,
                message=f"OBS log file not found: {obs_log_path}",
            )

        content = obs_log_path.read_text(errors="ignore")
        links = re.findall(r"CONNECTION: streaming over (Ethernet|Wi-Fi)", content)
        expected = [link.strip() for link in str(self.thresholds["expected"]).split(",")]
        message = f"Links in use: {', '.join(links) or 'none'} (expected: {', '.join(expected)})"
        losses = re.findall(r"CONNECTION: (Wi-Fi lost [^.]*)", content) if self.thresholds["lossless"] else []
        if losses:
            message += f"; {losses[0]}"
        return AssertionResult(
            status=AssertionStatus.PASS if links == expected and not losses else AssertionStatus.FAIL,
            name=self.name,
            message=message,
            details={"obs_log": str(obs_log_path)},
        )
