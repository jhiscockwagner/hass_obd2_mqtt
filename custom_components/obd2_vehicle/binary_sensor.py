"""Connectivity binary sensors."""

from __future__ import annotations

from homeassistant.components.binary_sensor import BinarySensorDeviceClass, BinarySensorEntity
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import ObdConfigEntry
from .coordinator import ObdCoordinator
from .entity import ObdEntity

PARALLEL_UPDATES = 0


async def async_setup_entry(
    hass: HomeAssistant, entry: ObdConfigEntry, async_add_entities: AddConfigEntryEntitiesCallback
) -> None:
    """Set up the connectivity sensors."""
    c = entry.runtime_data.coordinator
    async_add_entities([ObdDeviceOnline(c), ObdVehicleConnected(c), ObdMqttConnected(c)])


class _Base(ObdEntity, BinarySensorEntity):
    _attr_device_class = BinarySensorDeviceClass.CONNECTIVITY
    _attr_entity_category = EntityCategory.DIAGNOSTIC
    key = ""

    def __init__(self, coordinator: ObdCoordinator) -> None:
        super().__init__(coordinator)
        self._attr_unique_id = f"{self._device_id}_{self.key}"


class ObdDeviceOnline(_Base):
    """Is the interface reachable from Home Assistant? (never 'unavailable': it reports the loss itself)."""

    key = "device_online"
    _attr_translation_key = "device_online"

    @property
    def available(self) -> bool:
        """Always available."""
        return True

    @property
    def is_on(self) -> bool:
        """Last poll succeeded."""
        return self.coordinator.last_update_success


class ObdVehicleConnected(_Base):
    """Is the interface talking to a vehicle ECU?"""

    key = "obd_connected"
    _attr_translation_key = "obd_connected"

    @property
    def is_on(self) -> bool | None:
        """OBD link state."""
        return bool(self.coordinator.data.status.get("obd", {}).get("connected"))


class ObdMqttConnected(_Base):
    """Is the device connected to its MQTT broker?"""

    key = "mqtt_connected"
    _attr_translation_key = "mqtt_connected"

    @property
    def is_on(self) -> bool | None:
        """MQTT state."""
        return bool(self.coordinator.data.status.get("mqtt", {}).get("connected"))
