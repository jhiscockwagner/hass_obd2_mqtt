"""Shared entity base."""

from __future__ import annotations

from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.update_coordinator import CoordinatorEntity

from .const import DOMAIN
from .coordinator import ObdCoordinator


class ObdEntity(CoordinatorEntity[ObdCoordinator]):
    """Base class: all entities hang off the one OBD2 interface device."""

    _attr_has_entity_name = True

    def __init__(self, coordinator: ObdCoordinator) -> None:
        super().__init__(coordinator)
        self._device_id: str = coordinator.info["device_id"]
        self._attr_device_info = DeviceInfo(identifiers={(DOMAIN, self._device_id)})
