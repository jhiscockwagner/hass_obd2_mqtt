"""Route the HA test session's requests for the device to the C++ firmware simulator."""

from __future__ import annotations

import re

from pytest_homeassistant_custom_component.test_util.aiohttp import AiohttpClientMockResponse

from .conftest import load_fixture
from .sim_server import SimDevice

HOST = "obd2.local"
ZC_HOST = "192.0.2.10"
DEVICE_RE = re.compile(rf"http://(?:{re.escape(HOST)}|{re.escape(ZC_HOST)})(?::80)?/api/v1/.*")


class SimBridge:
    """Registers aioclient_mock handlers that talk to the simulator."""

    def __init__(self, sim: SimDevice) -> None:
        self.sim = sim
        self.unreachable = False
        self.fail_next_config = 0  # number of upcoming POST /config requests to answer with HTTP 500
        self.requests: list[tuple[str, str, bytes]] = []

    async def _handler(self, method, url, data):
        if self.unreachable:
            import aiohttp

            return AiohttpClientMockResponse(method, url, exc=aiohttp.ClientConnectionError("device offline"))
        body = data if isinstance(data, bytes) else (data or b"")
        if isinstance(body, str):
            body = body.encode()
        self.requests.append((method, url.path, body))
        if (
            self.fail_next_config
            and url.path.endswith("/config")
            and method.upper() == "POST"
            and "dry_run" not in url.query_string
        ):
            self.fail_next_config -= 1
            return AiohttpClientMockResponse(
                method,
                url,
                status=500,
                json={"ok": False, "error": {"code": "E_STORAGE", "message": "flash write failed"}},
            )
        status, payload = await self.sim._roundtrip(
            f"{method.upper()} {url.path} {url.query_string or '-'} {len(body)}".encode(), body
        )
        return AiohttpClientMockResponse(
            method, url, status=status, response=payload, headers={"Content-Type": "application/json"}
        )

    def install(self, aioclient_mock) -> None:
        aioclient_mock.get(DEVICE_RE, side_effect=self._handler)
        aioclient_mock.post(DEVICE_RE, side_effect=self._handler)


def mock_internet(
    aioclient_mock,
    *,
    nhtsa="nhtsa_rav4_hybrid.json",
    repos=None,
    generations=None,
    signalset="obdb_toyota_rav4_excerpt.json",
    repo="Toyota-RAV4",
):
    """Mock NHTSA + GitHub for one vehicle."""
    api, raw = "https://api.github.com", "https://raw.githubusercontent.com/OBDb"
    aioclient_mock.get(
        re.compile(r"https://vpic\.nhtsa\.dot\.gov/api/vehicles/DecodeVinValues/.*"), text=load_fixture(nhtsa)
    )
    names = repos or [
        "SAEJ1979",
        ".vehicle-template",
        "Toyota-RAV4",
        "Toyota-Camry",
        "Ford-F-150",
        "Ford-F-150-Lightning",
    ]
    aioclient_mock.get(
        f"{api}/orgs/OBDb/repos?per_page=100&page=1", json=[{"name": n, "default_branch": "main"} for n in names]
    )
    gens = (
        generations or "generations:\n  - name: Fifth\n    start_year: 2019\n    end_year: 2025\n    description: x\n"
    )
    for n in names:
        if not n.startswith("."):
            aioclient_mock.get(f"{raw}/{n}/main/generations.yaml", text=gens if n == repo else "generations: []\n")
    aioclient_mock.get(f"{api}/repos/OBDb/{repo}/contents/signalsets/v3", json=[{"name": "default.json"}])
    aioclient_mock.get(f"{raw}/{repo}/main/signalsets/v3/default.json", text=load_fixture(signalset))
    aioclient_mock.get(
        f"{raw}/SAEJ1979/main/signalsets/v3/default.json", text=load_fixture("obdb_saej1979_excerpt.json")
    )
    aioclient_mock.get(f"{api}/repos/OBDb/SAEJ1979/contents/signalsets/v3", json=[{"name": "default.json"}])
