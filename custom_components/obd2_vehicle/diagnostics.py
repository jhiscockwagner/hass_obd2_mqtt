"""Diagnostics download."""

from __future__ import annotations

from typing import Any

from homeassistant.components.diagnostics import async_redact_data
from homeassistant.core import HomeAssistant

from . import ObdConfigEntry
from .const import CONF_HOST, CONF_PASSWORD, CONF_USERNAME, CONF_VIN

TO_REDACT = {CONF_HOST, CONF_PASSWORD, CONF_USERNAME, CONF_VIN, "vin", "ip", "ssid", "host"}


async def async_get_config_entry_diagnostics(hass: HomeAssistant, entry: ObdConfigEntry) -> dict[str, Any]:
    """Return diagnostics (VIN, host and credentials redacted)."""
    data = entry.runtime_data.coordinator.data
    return async_redact_data(
        {
            "entry": {"data": dict(entry.data), "options": dict(entry.options)},
            "device": {
                "info": data.info,
                "status": data.status,
                "pids": {
                    "config_hash": data.config_hash,
                    "count": len(data.pid_list),
                    "enabled": [p["id"] for p in data.pid_list if p.get("enabled")],
                },
            },
        },
        TO_REDACT,
    )
