"""Constants for the OBD2 Vehicle integration."""

from __future__ import annotations

from datetime import timedelta
from typing import Final

DOMAIN: Final = "obd2_vehicle"

# Device REST contract (docs/communication_protocol.md)
API_VERSION: Final = 1
SCHEMA_VERSION: Final = 1
API_BASE: Final = "/api/v1"
DEFAULT_PORT: Final = 80
MAX_DEVICE_PIDS: Final = 200
MIN_INTERVAL_S: Final = 1.0  # conservative lower bound for polling intervals pushed to the device

CONF_HOST: Final = "host"
CONF_PORT: Final = "port"
CONF_USERNAME: Final = "username"
CONF_PASSWORD: Final = "password"
CONF_DEVICE_ID: Final = "device_id"
CONF_VIN: Final = "vin"
CONF_DECODED_VEHICLE: Final = "decoded_vehicle"  # raw NHTSA result (never edited by the user)
CONF_CONFIRMED_VEHICLE: Final = "confirmed_vehicle"  # user-confirmed identity (drives PID selection)
CONF_PID_SOURCE: Final = "pid_source"
CONF_SELECTED_GROUPS: Final = "selected_groups"
CONF_ACK_UNCERTAIN: Final = "acknowledge_uncertain"

SCAN_INTERVAL: Final = timedelta(seconds=30)

# External services
NHTSA_BASE: Final = "https://vpic.nhtsa.dot.gov/api"
OBDB_ORG: Final = "OBDb"
OBDB_API: Final = "https://api.github.com"
OBDB_RAW: Final = "https://raw.githubusercontent.com"
OBDB_GENERIC_REPO: Final = "SAEJ1979"
OBDB_CACHE_TTL: Final = timedelta(hours=24)
OBDB_NOTICE: Final = (
    "Vehicle signal definitions from the OBDb (https://github.com/OBDb), by OBDb "
    "contributors, licensed under CC BY-SA 4.0 (https://creativecommons.org/licenses/by-sa/4.0/)."
)

STORAGE_VERSION: Final = 1
