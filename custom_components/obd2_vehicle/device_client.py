"""Async client for the firmware's REST API (docs/communication_protocol.md)."""

from __future__ import annotations

import json
import logging
from typing import Any

import aiohttp

from .const import API_BASE, API_VERSION, MAX_DEVICE_PIDS, SCHEMA_VERSION
from .pid_translate import body_crc32, serialize

_LOGGER = logging.getLogger(__name__)
_MAX_BODY = 64 * 1024


class DeviceError(Exception):
    """Base class for device communication problems."""


class DeviceUnreachable(DeviceError):
    """The device did not answer (network error / timeout)."""


class DeviceAuthError(DeviceError):
    """HTTP basic credentials missing or wrong."""


class DeviceIncompatible(DeviceError):
    """The device speaks an API/schema version this integration does not."""


class DeviceRejected(DeviceError):
    """The device refused a request (validation, storage, ...)."""

    def __init__(self, code: str, message: str, details: list[dict[str, str]] | None = None, status: int = 0) -> None:
        super().__init__(f"{code}: {message}")
        self.code = code
        self.message = message
        self.details = details or []
        self.status = status


class DeviceClient:
    """Stateless REST client bound to one device."""

    def __init__(
        self,
        session: aiohttp.ClientSession,
        host: str,
        port: int = 80,
        username: str | None = None,
        password: str | None = None,
    ) -> None:
        self._session = session
        self._base = f"http://{host}:{port}{API_BASE}"
        self._auth = aiohttp.BasicAuth(username, password or "") if username else None

    @property
    def base_url(self) -> str:
        """Base URL of the REST API."""
        return self._base

    async def _request(
        self,
        method: str,
        path: str,
        *,
        body: bytes | None = None,
        params: dict[str, str] | None = None,
        timeout: float = 15,
    ) -> dict[str, Any]:
        try:
            async with self._session.request(
                method,
                f"{self._base}{path}",
                data=body,
                params=params,
                auth=self._auth,
                headers={"Content-Type": "application/json"} if body is not None else None,
                timeout=aiohttp.ClientTimeout(total=timeout),
            ) as resp:
                text = await resp.text()
                status = resp.status
        except (aiohttp.ClientError, TimeoutError) as err:
            raise DeviceUnreachable(f"cannot reach device: {err}") from err
        if status == 401:
            raise DeviceAuthError("authentication required or rejected")
        try:
            doc = json.loads(text)
        except json.JSONDecodeError as err:
            raise DeviceError(f"device returned non-JSON (HTTP {status})") from err
        if not isinstance(doc, dict):
            raise DeviceError("unexpected response shape")
        if status >= 400 or doc.get("ok") is False:
            err_obj = doc.get("error") or {}
            raise DeviceRejected(
                str(err_obj.get("code", "E_UNKNOWN")),
                str(err_obj.get("message", f"HTTP {status}")),
                doc.get("errors") if isinstance(doc.get("errors"), list) else None,
                status,
            )
        return doc

    # ---- reads
    async def get_info(self) -> dict[str, Any]:
        """Device identification and capability document; verifies version compatibility."""
        info = await self._request("GET", "/info")
        if info.get("api_version") != API_VERSION or info.get("schema_version") != SCHEMA_VERSION:
            raise DeviceIncompatible(
                f"device api/schema {info.get('api_version')}/{info.get('schema_version')} "
                f"!= integration {API_VERSION}/{SCHEMA_VERSION}"
            )
        if not info.get("device_id"):
            raise DeviceError("device did not report a device_id")
        return info

    async def get_status(self) -> dict[str, Any]:
        """Runtime status."""
        return await self._request("GET", "/status")

    async def get_vehicle(self) -> dict[str, Any]:
        """VIN and vehicle information as seen by the device."""
        return await self._request("GET", "/vehicle")

    async def get_pids(self) -> dict[str, Any]:
        """All configured PIDs with the device-side selection and last values."""
        return await self._request("GET", "/pids")

    async def request_vin_read(self) -> None:
        """Ask the device to (re-)read the VIN from the vehicle."""
        await self._request("POST", "/vin/read", body=b"{}")

    # ---- writes
    async def push_config(
        self, config: dict[str, Any], *, dry_run: bool = False, apply_defaults: bool = False
    ) -> dict[str, Any]:
        """Deliver a configuration and verify the acknowledgement.

        The device validates before persisting and answers with the CRC32 of the bytes it
        received plus ``persisted``; anything else is treated as a failed delivery, so the
        caller never assumes an unconfirmed configuration is active.
        """
        if len(config.get("pids", [])) > MAX_DEVICE_PIDS:
            raise DeviceRejected("E_TOO_LARGE", f"more than {MAX_DEVICE_PIDS} PIDs selected")
        body = serialize(config)
        if len(body) > _MAX_BODY:
            raise DeviceRejected("E_TOO_LARGE", f"configuration is {len(body)} bytes (max {_MAX_BODY})")
        params: dict[str, str] = {}
        if dry_run:
            params["dry_run"] = "1"
        if apply_defaults:
            params["apply_defaults"] = "1"
        ack = await self._request("POST", "/config", body=body, params=params or None, timeout=40)
        if ack.get("received_bytes") != len(body) or ack.get("body_crc32") != body_crc32(body):
            raise DeviceRejected("E_ACK", "device acknowledged different bytes than were sent (transmission error)")
        if not dry_run and ack.get("persisted") is not True:
            raise DeviceRejected("E_STORAGE", "device did not confirm that the configuration was persisted")
        return ack
