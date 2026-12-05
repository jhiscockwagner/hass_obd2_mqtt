"""OBD2 Vehicle: Home Assistant integration for the ESPHome OBD-II interface firmware."""

from __future__ import annotations

import logging
from dataclasses import dataclass

from homeassistant.config_entries import ConfigEntry
from homeassistant.const import Platform
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import ConfigEntryAuthFailed, ConfigEntryNotReady
from homeassistant.helpers import device_registry as dr
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from .const import CONF_DEVICE_ID, CONF_HOST, CONF_PASSWORD, CONF_PORT, CONF_USERNAME, DOMAIN
from .coordinator import ObdCoordinator
from .device_client import DeviceAuthError, DeviceClient, DeviceError, DeviceIncompatible, DeviceUnreachable

_LOGGER = logging.getLogger(__name__)
PLATFORMS: list[Platform] = [Platform.SENSOR, Platform.BINARY_SENSOR]


@dataclass
class ObdRuntimeData:
    """Per-entry runtime objects."""

    coordinator: ObdCoordinator
    client: DeviceClient


type ObdConfigEntry = ConfigEntry[ObdRuntimeData]


def client_from_entry(hass: HomeAssistant, entry: ConfigEntry) -> DeviceClient:
    """Build a device client from stored connection data."""
    return DeviceClient(
        async_get_clientsession(hass),
        entry.data[CONF_HOST],
        entry.data.get(CONF_PORT, 80),
        entry.data.get(CONF_USERNAME),
        entry.data.get(CONF_PASSWORD),
    )


async def async_setup_entry(hass: HomeAssistant, entry: ObdConfigEntry) -> bool:
    """Set up from a config entry."""
    client = client_from_entry(hass, entry)
    try:
        info = await client.get_info()
    except DeviceAuthError as err:
        raise ConfigEntryAuthFailed(str(err)) from err
    except DeviceUnreachable as err:
        raise ConfigEntryNotReady(str(err)) from err
    except DeviceIncompatible as err:
        raise ConfigEntryNotReady(f"incompatible firmware: {err}") from err
    except DeviceError as err:
        raise ConfigEntryNotReady(str(err)) from err
    if info["device_id"] != entry.data[CONF_DEVICE_ID]:
        raise ConfigEntryNotReady(f"host now answers as '{info['device_id']}', expected '{entry.data[CONF_DEVICE_ID]}'")

    coordinator = ObdCoordinator(hass, entry, client, info)
    await coordinator.async_config_entry_first_refresh()
    entry.runtime_data = ObdRuntimeData(coordinator=coordinator, client=client)

    dr.async_get(hass).async_get_or_create(
        config_entry_id=entry.entry_id,
        identifiers={(DOMAIN, info["device_id"])},
        manufacturer="OBD2 Vehicle",
        model=str(info.get("board", "OBD-II interface")),
        name=entry.title,
        sw_version=str(info.get("fw_version", "")),
        configuration_url=f"http://{entry.data[CONF_HOST]}:{entry.data.get(CONF_PORT, 80)}/",
    )
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    entry.async_on_unload(entry.add_update_listener(_async_options_updated))
    return True


async def _async_options_updated(hass: HomeAssistant, entry: ObdConfigEntry) -> None:
    await hass.config_entries.async_reload(entry.entry_id)


async def async_unload_entry(hass: HomeAssistant, entry: ObdConfigEntry) -> bool:
    """Unload a config entry."""
    return await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
