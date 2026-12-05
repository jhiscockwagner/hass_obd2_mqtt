"""Sensors: diagnostic sensors plus one dynamic sensor per *selected* (device-enabled) PID."""

from __future__ import annotations

import logging
from collections.abc import Callable
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
from typing import Any

from homeassistant.components.sensor import (
    SensorDeviceClass,
    SensorEntity,
    SensorEntityDescription,
    SensorStateClass,
)
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers import entity_registry as er
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import ObdConfigEntry
from .coordinator import ObdCoordinator, ObdData
from .entity import ObdEntity

_LOGGER = logging.getLogger(__name__)
PARALLEL_UPDATES = 0

_VALID_DEVICE_CLASSES = {c.value for c in SensorDeviceClass}
_VALID_STATE_CLASSES = {c.value for c in SensorStateClass}


@dataclass(frozen=True, kw_only=True)
class ObdSensorDescription(SensorEntityDescription):
    """Description with a value extractor."""

    value_fn: Callable[[ObdData], Any]


def _last_publish(data: ObdData) -> datetime | None:
    age = data.status.get("mqtt", {}).get("last_publish_age_ms")
    return None if age is None else datetime.now(UTC) - timedelta(milliseconds=age)


DIAGNOSTIC_SENSORS: tuple[ObdSensorDescription, ...] = (
    ObdSensorDescription(
        key="vin",
        translation_key="vin",
        icon="mdi:identifier",
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: d.status.get("obd", {}).get("vin") or None,
    ),
    ObdSensorDescription(
        key="firmware",
        translation_key="firmware",
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=lambda d: d.status.get("fw_version"),
    ),
    ObdSensorDescription(
        key="configured_pids",
        translation_key="configured_pids",
        entity_category=EntityCategory.DIAGNOSTIC,
        state_class=SensorStateClass.MEASUREMENT,
        value_fn=lambda d: d.status.get("pids", {}).get("configured"),
    ),
    ObdSensorDescription(
        key="active_pids",
        translation_key="active_pids",
        entity_category=EntityCategory.DIAGNOSTIC,
        state_class=SensorStateClass.MEASUREMENT,
        value_fn=lambda d: d.status.get("pids", {}).get("enabled"),
    ),
    ObdSensorDescription(
        key="mqtt_last_publish",
        translation_key="mqtt_last_publish",
        device_class=SensorDeviceClass.TIMESTAMP,
        entity_category=EntityCategory.DIAGNOSTIC,
        value_fn=_last_publish,
    ),
)


async def async_setup_entry(
    hass: HomeAssistant, entry: ObdConfigEntry, async_add_entities: AddConfigEntryEntitiesCallback
) -> None:
    """Create diagnostic sensors and keep PID sensors in sync with the device selection."""
    coordinator = entry.runtime_data.coordinator
    async_add_entities(ObdDiagnosticSensor(coordinator, d) for d in DIAGNOSTIC_SENSORS)
    known: set[str] = set()
    last_hash: dict[str, str | None] = {"v": None}

    @callback
    def _sync() -> None:
        data = coordinator.data
        if data is None:
            return
        new = []
        for pid in data.pid_list:
            if pid.get("enabled") and pid["id"] not in known:
                known.add(pid["id"])
                new.append(ObdPidSensor(coordinator, pid["id"]))
        if new:
            async_add_entities(new)
        # PIDs that disappeared from the *definition set* are removed from the registry.
        if data.config_hash != last_hash["v"]:
            last_hash["v"] = data.config_hash
            _cleanup_removed(hass, entry, coordinator, data)
            known.intersection_update(data.pid_by_id)

    _sync()
    entry.async_on_unload(coordinator.async_add_listener(_sync))


def _cleanup_removed(hass: HomeAssistant, entry: ObdConfigEntry, coordinator: ObdCoordinator, data: ObdData) -> None:
    registry = er.async_get(hass)
    prefix = f"{coordinator.info['device_id']}_pid_"
    for ent in er.async_entries_for_config_entry(registry, entry.entry_id):
        if ent.unique_id.startswith(prefix) and ent.unique_id[len(prefix) :] not in data.pid_by_id:
            _LOGGER.debug("removing entity for PID that left the configuration: %s", ent.entity_id)
            registry.async_remove(ent.entity_id)


class ObdDiagnosticSensor(ObdEntity, SensorEntity):
    """Fixed diagnostic sensor."""

    entity_description: ObdSensorDescription

    def __init__(self, coordinator: ObdCoordinator, description: ObdSensorDescription) -> None:
        super().__init__(coordinator)
        self.entity_description = description
        self._attr_unique_id = f"{self._device_id}_{description.key}"

    @property
    def native_value(self) -> Any:
        """Current value."""
        return self.entity_description.value_fn(self.coordinator.data)


class ObdPidSensor(ObdEntity, SensorEntity):
    """One selected PID.  The unique id depends only on the device id and PID id (stable)."""

    _attr_options: list[str] | None = None

    def __init__(self, coordinator: ObdCoordinator, pid_id: str) -> None:
        super().__init__(coordinator)
        self._pid_id = pid_id
        self._attr_unique_id = f"{self._device_id}_pid_{pid_id}"
        pid = coordinator.data.pid_by_id[pid_id]
        self._attr_name = pid.get("name") or pid_id
        self._apply_static(pid)

    def _apply_static(self, pid: dict[str, Any]) -> None:
        options = pid.get("options")
        if options:
            self._attr_device_class = SensorDeviceClass.ENUM
            self._attr_options = list(dict.fromkeys(options))
            self._attr_native_unit_of_measurement = None
            self._attr_state_class = None
            return
        dc = pid.get("device_class")
        sc = pid.get("state_class")
        self._attr_device_class = SensorDeviceClass(dc) if dc in _VALID_DEVICE_CLASSES else None
        self._attr_state_class = SensorStateClass(sc) if sc in _VALID_STATE_CLASSES else None
        self._attr_native_unit_of_measurement = pid.get("unit") or None

    @property
    def _pid(self) -> dict[str, Any] | None:
        data = self.coordinator.data
        return data.pid_by_id.get(self._pid_id) if data else None

    @property
    def available(self) -> bool:
        """Unavailable when the device is unreachable or the PID was disabled/removed on the device."""
        pid = self._pid
        return super().available and pid is not None and bool(pid.get("enabled"))

    @property
    def native_value(self) -> Any:
        """Latest decoded value (label for enumerations)."""
        pid = self._pid
        if not pid:
            return None
        state = pid.get("state", {})
        if not state.get("has_value"):
            return None
        if self._attr_device_class is SensorDeviceClass.ENUM:
            text = state.get("text")
            return text if text in (self._attr_options or []) else None
        return state.get("value")

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        """Where the value comes from and how fresh it is."""
        pid = self._pid
        if not pid:
            return None
        st = pid.get("state", {})
        return {
            "group": pid.get("group"),
            "request": f"{pid.get('service')} {pid.get('pid')} ({pid.get('tx')}->{pid.get('rx')})",
            "age_ms": st.get("age_ms"),
            "error": st.get("error") or None,
        }
