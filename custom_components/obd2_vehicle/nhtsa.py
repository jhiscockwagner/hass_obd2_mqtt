"""NHTSA vPIC client (``DecodeVinValues`` endpoint) and response parsing."""

from __future__ import annotations

import logging
from typing import Any

import aiohttp

from .const import NHTSA_BASE
from .vehicle import DecodedVehicle

_LOGGER = logging.getLogger(__name__)


class NhtsaError(Exception):
    """vPIC could not be reached or returned something unusable."""


def _s(record: dict[str, Any], key: str) -> str:
    value = record.get(key)
    return value.strip() if isinstance(value, str) else ""


def parse_decode_response(vin: str, payload: dict[str, Any]) -> DecodedVehicle:
    """Parse a ``DecodeVinValues`` JSON document.

    vPIC always returns a single flat record in ``Results`` whose fields are frequently blank;
    ``ErrorCode`` may contain several comma separated codes ("0", "1,6", "8", ...).  Nothing is
    guessed here: blank means unknown.
    """
    results = payload.get("Results")
    if not isinstance(results, list) or not results or not isinstance(results[0], dict):
        raise NhtsaError("vPIC response did not contain a result record")
    rec = results[0]
    codes = [c.strip() for c in _s(rec, "ErrorCode").split(",") if c.strip()]
    year_raw = _s(rec, "ModelYear")
    year = int(year_raw) if year_raw.isdigit() else None
    return DecodedVehicle(
        vin=vin,
        make=_s(rec, "Make"),
        manufacturer=_s(rec, "Manufacturer"),
        model=_s(rec, "Model"),
        model_year=year,
        trim=_s(rec, "Trim"),
        series=_s(rec, "Series"),
        body_class=_s(rec, "BodyClass"),
        drive_type=_s(rec, "DriveType"),
        fuel_primary=_s(rec, "FuelTypePrimary"),
        fuel_secondary=_s(rec, "FuelTypeSecondary"),
        electrification=_s(rec, "ElectrificationLevel"),
        engine_model=_s(rec, "EngineModel"),
        engine_cylinders=_s(rec, "EngineCylinders"),
        displacement_l=_s(rec, "DisplacementL"),
        vehicle_type=_s(rec, "VehicleType"),
        error_codes=codes,
        error_text=_s(rec, "ErrorText"),
        raw=dict(rec),
    )


class NhtsaClient:
    """Thin async client; all network access goes through the injected session."""

    def __init__(self, session: aiohttp.ClientSession, base: str = NHTSA_BASE) -> None:
        self._session = session
        self._base = base.rstrip("/")

    async def decode(self, vin: str, model_year: int | None = None) -> DecodedVehicle:
        """Decode a VIN.  Raises :class:`NhtsaError` on transport/format problems."""
        url = f"{self._base}/vehicles/DecodeVinValues/{vin}"
        params = {"format": "json"}
        if model_year:
            params["modelyear"] = str(model_year)
        try:
            async with self._session.get(url, params=params, timeout=aiohttp.ClientTimeout(total=20)) as resp:
                if resp.status != 200:
                    raise NhtsaError(f"vPIC returned HTTP {resp.status}")
                payload = await resp.json(content_type=None)
        except (aiohttp.ClientError, TimeoutError) as err:
            raise NhtsaError(f"could not reach vPIC: {err}") from err
        if not isinstance(payload, dict):
            raise NhtsaError("unexpected vPIC response")
        return parse_decode_response(vin, payload)
