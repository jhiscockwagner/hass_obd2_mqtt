"""Shared fixtures."""

from __future__ import annotations

import json
import subprocess
from pathlib import Path

import pytest

FIXTURES = Path(__file__).parent / "fixtures"
REPO = Path(__file__).resolve().parents[2]


def load_fixture(name: str) -> str:
    """Read a fixture file."""
    return (FIXTURES / name).read_text()


def load_json(name: str):
    """Read a JSON fixture."""
    return json.loads(load_fixture(name))


@pytest.fixture
def auto_enable_custom_integrations(enable_custom_integrations):
    """Allow loading custom_components in HA tests."""
    return


@pytest.fixture(scope="session")
def device_sim_binary() -> Path:
    """Build the C++ firmware-model simulator once per session (skipped without g++)."""
    exe = REPO / "tests" / "firmware" / "device_sim"
    try:
        subprocess.run(
            ["make", "-C", str(REPO / "tests" / "firmware"), "device_sim"], check=True, capture_output=True, timeout=300
        )
    except (OSError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as err:
        pytest.skip(f"cannot build firmware simulator: {err}")
    return exe
