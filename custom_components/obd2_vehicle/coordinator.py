"""Data update coordinator: one status + one PID-list request per interval."""

from __future__ import annotations

import logging
from typing import Any

from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed

from .const import SCAN_INTERVAL
from .device_client import DeviceAuthError, DeviceClient, DeviceError

_LOGGER = logging.getLogger(__name__)


class ObdData:
    """Snapshot handed to entities."""

    def __init__(self, info: dict[str, Any], status: dict[str, Any], pids: dict[str, Any]) -> None:
        self.info = info
        self.status = status
        self.pids = pids
        self.pid_list: list[dict[str, Any]] = pids.get("pids", [])
        self.pid_by_id: dict[str, dict[str, Any]] = {p["id"]: p for p in self.pid_list}

    @property
    def config_hash(self) -> str:
        """Hash of the active definition set (changes when definitions change)."""
        return str(self.pids.get("config_hash", ""))


class ObdCoordinator(DataUpdateCoordinator[ObdData]):
    """Polls the device; per-PID values come from the single ``/pids`` response."""

    config_entry: ConfigEntry

    def __init__(self, hass: HomeAssistant, entry: ConfigEntry, client: DeviceClient, info: dict[str, Any]) -> None:
        super().__init__(hass, _LOGGER, config_entry=entry, name=f"OBD2 {entry.title}", update_interval=SCAN_INTERVAL)
        self.client = client
        self.info = info

    async def _async_update_data(self) -> ObdData:
        try:
            status = await self.client.get_status()
            pids = await self.client.get_pids()
        except DeviceAuthError as err:
            self.config_entry.async_start_reauth(self.hass)
            raise UpdateFailed(str(err)) from err
        except DeviceError as err:
            raise UpdateFailed(str(err)) from err
        return ObdData(self.info, status, pids)
