"""HTTP front-end for the C++ firmware simulator (tests/firmware/device_sim).

The simulator runs the *real* firmware model (``core_device_model.h``); this module only translates
HTTP requests into its stdin/stdout protocol, so the integration's DeviceClient exercises the same
validation, persistence and API code that runs on the device.
"""

from __future__ import annotations

import asyncio
import tempfile
from pathlib import Path

from aiohttp import web


class SimDevice:
    """Spawn the simulator and expose it on a local TCP port."""

    def __init__(self, binary: Path) -> None:
        self._binary = binary
        self._tmp = tempfile.TemporaryDirectory(prefix="obd2sim_")
        self._proc: asyncio.subprocess.Process | None = None
        self._lock = asyncio.Lock()
        self._runner: web.AppRunner | None = None
        self.port = 0
        self.requests: list[tuple[str, str, str, bytes]] = []

    async def start(self, http: bool = True) -> None:
        self._proc = await asyncio.create_subprocess_exec(
            str(self._binary),
            self._tmp.name,
            stdin=asyncio.subprocess.PIPE,
            stdout=asyncio.subprocess.PIPE,
        )
        if not http:
            return
        app = web.Application(client_max_size=1024 * 1024)
        app.router.add_route("*", "/{tail:.*}", self._handle)
        self._runner = web.AppRunner(app)
        await self._runner.setup()
        site = web.TCPSite(self._runner, "127.0.0.1", 0)
        await site.start()
        self.port = site._server.sockets[0].getsockname()[1]  # type: ignore[union-attr]

    async def stop(self) -> None:
        if self._runner:
            await self._runner.cleanup()
        if self._proc:
            self._proc.stdin.close()  # type: ignore[union-attr]
            await self._proc.wait()
        self._tmp.cleanup()

    async def _roundtrip(self, header: bytes, body: bytes = b"") -> tuple[int, bytes]:
        assert self._proc and self._proc.stdin and self._proc.stdout
        async with self._lock:
            self._proc.stdin.write(header + b"\n" + body)
            await self._proc.stdin.drain()
            line = await self._proc.stdout.readline()
            status, length = line.split()
            data = await self._proc.stdout.readexactly(int(length))
            return int(status), data

    async def command(self, text: str) -> None:
        """REBOOT, FAIL_WRITES n, POLL ms."""
        await self._roundtrip(text.encode())

    async def poll(self, ms: int = 6000) -> None:
        """Advance simulated time (runs the polling engine against the simulated ECU)."""
        await self.command(f"POLL {ms}")

    async def _handle(self, request: web.Request) -> web.Response:
        body = await request.read()
        query = request.query_string or "-"
        self.requests.append((request.method, request.path, query, body))
        status, data = await self._roundtrip(f"{request.method} {request.path} {query} {len(body)}".encode(), body)
        return web.Response(status=status, body=data, content_type="application/json")
