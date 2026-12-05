"""Translate OBDb signal definitions into the device's PID configuration (schema v1).

The device only understands a deliberately small, read-only subset.  Anything that cannot be
represented faithfully (synthetic signals, unsupported services, bit-level little endian,
underivable response ids, ...) is *dropped and reported*, never approximated.
"""

from __future__ import annotations

import json
import re
import zlib
from dataclasses import dataclass, field
from typing import Any

from .const import MAX_DEVICE_PIDS, MIN_INTERVAL_S, SCHEMA_VERSION
from .pid_database import ObdbCommand, ObdbSignal, SignalSet
from .vehicle import ConfirmedVehicle

# Services the firmware accepts (kept in sync with firmware is_service_allowed()).
ALLOWED_SERVICES = {"01", "02", "09", "21", "22"}
_PID_LEN = {"01": (1, 1), "09": (1, 1), "02": (2, 2), "22": (2, 2), "21": (1, 2)}
_ID_RE = re.compile(r"^[A-Za-z0-9_.\-]{1,48}$")


@dataclass(frozen=True)
class UnitInfo:
    """Home Assistant presentation for an OBDb unit."""

    unit: str | None
    device_class: str | None = None
    state_class: str | None = "measurement"


_UNITS: dict[str, UnitInfo] = {
    "celsius": UnitInfo("°C", "temperature"),
    "fahrenheit": UnitInfo("°F", "temperature"),
    "kelvin": UnitInfo("K", "temperature"),
    "percent": UnitInfo("%"),
    "volts": UnitInfo("V", "voltage"),
    "millivolts": UnitInfo("mV", "voltage"),
    "amps": UnitInfo("A", "current"),
    "milliamps": UnitInfo("mA", "current"),
    "watts": UnitInfo("W", "power"),
    "kilowatts": UnitInfo("kW", "power"),
    "kilowattHours": UnitInfo("kWh", "energy", "total"),
    "rpm": UnitInfo("rpm"),
    "hertz": UnitInfo("Hz", "frequency"),
    "kilopascal": UnitInfo("kPa", "pressure"),
    "pascal": UnitInfo("Pa", "pressure"),
    "bars": UnitInfo("bar", "pressure"),
    "psi": UnitInfo("psi", "pressure"),
    "kilometersPerHour": UnitInfo("km/h", "speed"),
    "milesPerHour": UnitInfo("mph", "speed"),
    "metersPerSecond": UnitInfo("m/s", "speed"),
    "metersPerSecondSquared": UnitInfo("m/s²"),
    "kilometers": UnitInfo("km", "distance", "total"),
    "miles": UnitInfo("mi", "distance", "total"),
    "meters": UnitInfo("m", "distance"),
    "seconds": UnitInfo("s", "duration"),
    "milliseconds": UnitInfo("ms", "duration"),
    "minutes": UnitInfo("min", "duration"),
    "hours": UnitInfo("h", "duration"),
    "gramsPerSecond": UnitInfo("g/s"),
    "degrees": UnitInfo("°"),
    "liters": UnitInfo("L", "volume_storage"),
    "ohms": UnitInfo("Ω"),
    "scalar": UnitInfo(None),
    "unknown": UnitInfo(None),
}

# 1-bit style units carry their meaning in the unit name: value 0 -> first word, 1 -> second.
_ENUM_UNITS: dict[str, dict[str, str]] = {
    "offon": {"0": "Off", "1": "On"},
    "noyes": {"0": "No", "1": "Yes"},
    "yesno": {"0": "Yes", "1": "No"},
}


def unit_info(obdb_unit: str | None) -> UnitInfo:
    """Map an OBDb unit to HA presentation (unknown units become unit-less)."""
    if not obdb_unit:
        return UnitInfo(None)
    return _UNITS.get(obdb_unit, UnitInfo(None))


@dataclass
class Dropped:
    """A signal that could not be sent to the device, with the reason."""

    id: str
    reason: str


@dataclass
class TranslationResult:
    """Output of :func:`translate`."""

    pids: list[dict[str, Any]] = field(default_factory=list)
    dropped: list[Dropped] = field(default_factory=list)
    groups: dict[str, int] = field(default_factory=dict)  # path -> number of translatable signals
    notices: list[str] = field(default_factory=list)


def derive_response_id(hdr: str, rax: str | None) -> str | None:
    """Response CAN id: explicit ``rax`` or the ISO 15765-4 convention for the request id."""
    hdr = hdr.upper().strip()
    if rax:
        return rax.upper().strip()
    if re.fullmatch(r"7[0-9A-F]{2}", hdr):  # 11-bit: physical request 7E0..7E7 -> response +8
        return f"{int(hdr, 16) + 8:03X}"
    m = re.fullmatch(r"18DA([0-9A-F]{2})([0-9A-F]{2})", hdr)  # 29-bit: swap target/source
    if m:
        return f"18DA{m.group(2)}{m.group(1)}"
    return None


def _num(v: Any, default: float) -> float:
    return float(v) if isinstance(v, (int, float)) and not isinstance(v, bool) else default


def _translate_signal(
    cmd: ObdbCommand, sig: ObdbSignal, service: str, pid: str, rx: str
) -> tuple[dict[str, Any] | None, str]:
    f = sig.fmt
    length = f.get("len")
    if not isinstance(length, int) or not 1 <= length <= 32:
        return None, f"unsupported field length {length!r}"
    bix = f.get("bix", 0)
    if not isinstance(bix, int) or bix < 0:
        return None, "invalid bit index"
    div = _num(f.get("div"), 1.0)
    if div == 0:
        return None, "division by zero in scaling"
    le = bool(f.get("blsb", False))
    if le and (bix % 8 or length % 8):
        return None, "bit-level little-endian field is not byte aligned"
    if bix + length > 256 * 8:
        return None, "field beyond supported response size"

    obdb_unit = f.get("unit")
    info = unit_info(obdb_unit if isinstance(obdb_unit, str) else None)
    mapping: dict[str, str] | None = None
    if isinstance(f.get("map"), dict):
        mapping = {}
        for k, v in f["map"].items():
            label = v.get("value") if isinstance(v, dict) else v
            desc = v.get("description") if isinstance(v, dict) else None
            try:
                mapping[str(int(k, 0) if isinstance(k, str) else int(k))] = str(desc or label)
            except (TypeError, ValueError):
                return None, f"non-numeric map key {k!r}"
    elif isinstance(obdb_unit, str) and obdb_unit in _ENUM_UNITS and length <= 8:
        mapping = dict(_ENUM_UNITS[obdb_unit])
    if mapping is not None and len(mapping) > 64:
        return None, "too many enumeration values"

    # Enumerations are text sensors: they must not carry a unit or state class.
    unit = info.unit if mapping is None else ""
    device_class = info.device_class if mapping is None else None
    state_class = info.state_class if (mapping is None and info.unit is not None) else None
    if mapping is None and info.unit is None:
        state_class = "measurement" if f.get("unit") == "scalar" else None

    if not _ID_RE.match(sig.id):
        return None, "signal id contains unsupported characters"

    out: dict[str, Any] = {
        "id": sig.id,
        "name": sig.name[:96],
        "group": sig.path[:64],
        "tx": cmd.hdr.upper(),
        "rx": rx,
        "ext": cmd.eax.upper() if cmd.eax else None,
        "service": service,
        "pid": pid,
        "bit_start": bix,
        "bit_len": length,
        "mul": _num(f.get("mul"), 1.0),
        "div": div,
        "add": _num(f.get("add"), 0.0),
        "signed": bool(f.get("sign", False)),
        "le": le,
        "null_min": f["nullmin"] if isinstance(f.get("nullmin"), (int, float)) else None,
        "null_max": f["nullmax"] if isinstance(f.get("nullmax"), (int, float)) else None,
        "unit": (unit or "")[:16],
        "device_class": device_class,
        "state_class": state_class,
        "interval_s": max(MIN_INTERVAL_S, min(cmd.freq, 86400.0)),
        "enabled": bool(sig.suggested_metric) and not sig.hidden,
    }
    if mapping is not None:
        out["map"] = mapping
    return out, ""


def translate(signalset: SignalSet, year: int | None, *, include_hidden: bool = False) -> TranslationResult:
    """Translate every usable signal for ``year``."""
    res = TranslationResult()
    if signalset.notice:
        res.notices.append(signalset.notice)
    if signalset.synthetics:
        res.dropped.append(
            Dropped(
                "(synthetics)",
                f"{signalset.synthetics} synthetic/derived signal(s) need formula evaluation, which the device does not do",
            )
        )
    seen: set[str] = set()
    for cmd in signalset.commands_for_year(year):
        if len(cmd.cmd) != 1:
            for s in cmd.signals:
                res.dropped.append(Dropped(s.id, "command has several services"))
            continue
        ((service, pid),) = cmd.cmd.items()
        service, pid = service.upper(), pid.upper()
        reason = ""
        if service not in ALLOWED_SERVICES:
            reason = f"service {service} is not permitted (device is read-only)"
        elif not re.fullmatch(r"[0-9A-F]+", pid) or len(pid) % 2:
            reason = "malformed pid"
        else:
            lo, hi = _PID_LEN[service]
            if not lo <= len(pid) // 2 <= hi:
                reason = "wrong pid length for service"
        rx = derive_response_id(cmd.hdr, cmd.rax)
        if not reason and rx is None:
            reason = "response id unknown and not derivable from the request id"
        if not reason and not (
            (len(cmd.hdr) <= 3 and len(rx or "") <= 3) or (len(cmd.hdr) == 8 and len(rx or "") == 8)
        ):
            reason = "request/response id widths differ"
        for s in cmd.signals:
            if s.hidden and not include_hidden:
                continue
            if reason:
                res.dropped.append(Dropped(s.id, reason))
                continue
            if s.id in seen:
                res.dropped.append(Dropped(s.id, "duplicate signal id"))
                continue
            pid_dict, why = _translate_signal(cmd, s, service, pid, rx or "")
            if pid_dict is None:
                res.dropped.append(Dropped(s.id, why))
                continue
            seen.add(s.id)
            res.pids.append(pid_dict)
            res.groups[s.path] = res.groups.get(s.path, 0) + 1
    return res


def select_groups(result: TranslationResult, groups: set[str]) -> list[dict[str, Any]]:
    """PIDs belonging to the chosen groups, honouring the device's capacity."""
    chosen = [p for p in result.pids if p["group"] in groups]
    return chosen


def default_groups(result: TranslationResult) -> list[str]:
    """Groups pre-selected in the UI: those with a recommended signal, within device capacity."""
    ranked = sorted(
        result.groups,
        key=lambda g: (-sum(1 for p in result.pids if p["group"] == g and p["enabled"]), g),
    )
    chosen: list[str] = []
    total = 0
    for g in ranked:
        n = result.groups[g]
        if total + n > MAX_DEVICE_PIDS:
            continue
        if any(p["enabled"] for p in result.pids if p["group"] == g):
            chosen.append(g)
            total += n
    return chosen


def build_device_config(
    vehicle: ConfirmedVehicle, source: str, match: str, pids: list[dict[str, Any]]
) -> dict[str, Any]:
    """Assemble the document POSTed to ``/api/v1/config``."""
    return {
        "schema_version": SCHEMA_VERSION,
        "vehicle": {
            "vin": vehicle.vin,
            "make": vehicle.make,
            "model": vehicle.model,
            "year": vehicle.year,
            "variant": vehicle.variant or str(vehicle.powertrain),
            "source": source,
            "match": match,
        },
        "pids": pids,
    }


def serialize(config: dict[str, Any]) -> bytes:
    """Deterministic compact JSON (what is sent and what the device CRCs)."""
    return json.dumps(config, separators=(",", ":"), ensure_ascii=False).encode()


def body_crc32(body: bytes) -> str:
    """CRC32 in the device's response format (8 lower-case hex digits)."""
    return f"{zlib.crc32(body) & 0xFFFFFFFF:08x}"
