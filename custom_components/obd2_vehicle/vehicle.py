"""Vehicle identity models.

The raw NHTSA decode (:class:`DecodedVehicle`) and the user-confirmed identity
(:class:`ConfirmedVehicle`) are intentionally separate types: only the confirmed identity
drives PID selection, and the raw decode is retained untouched for diagnostics.
"""

from __future__ import annotations

from dataclasses import asdict, dataclass, field
from enum import StrEnum
from typing import Any


class Powertrain(StrEnum):
    """Coarse powertrain class used for variant disambiguation."""

    UNKNOWN = "unknown"
    ICE = "ice"  # conventional combustion engine
    MHEV = "mhev"  # mild hybrid (48 V) - behaves like ICE for diagnostics
    HEV = "hev"  # strong hybrid
    PHEV = "phev"  # plug-in hybrid
    BEV = "bev"  # battery electric
    FCEV = "fcev"  # fuel-cell electric


ELECTRIFIED = {Powertrain.HEV, Powertrain.PHEV, Powertrain.BEV, Powertrain.FCEV}


@dataclass
class DecodedVehicle:
    """Result of an NHTSA vPIC decode, kept close to the source."""

    vin: str
    make: str = ""
    manufacturer: str = ""
    model: str = ""
    model_year: int | None = None
    trim: str = ""
    series: str = ""
    body_class: str = ""
    drive_type: str = ""
    fuel_primary: str = ""
    fuel_secondary: str = ""
    electrification: str = ""
    engine_model: str = ""
    engine_cylinders: str = ""
    displacement_l: str = ""
    vehicle_type: str = ""
    error_codes: list[str] = field(default_factory=list)
    error_text: str = ""
    raw: dict[str, Any] = field(default_factory=dict)

    @property
    def decode_ok(self) -> bool:
        """True when vPIC reported no errors (code 0)."""
        return self.error_codes == ["0"]

    @property
    def has_identity(self) -> bool:
        """True when at least make and model were decoded."""
        return bool(self.make and self.model)

    def to_dict(self) -> dict[str, Any]:
        """Serialise for storage."""
        return asdict(self)

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> DecodedVehicle:
        """Deserialise from storage."""
        known = {k: v for k, v in data.items() if k in cls.__dataclass_fields__}
        return cls(**known)


@dataclass
class ConfirmedVehicle:
    """User-confirmed identity: this, not the raw decode, selects the PID set."""

    vin: str
    make: str
    model: str
    year: int | None
    powertrain: Powertrain = Powertrain.UNKNOWN
    variant: str = ""  # free text (trim, engine) shown to the user / stored on the device
    manually_edited: bool = False

    def to_dict(self) -> dict[str, Any]:
        """Serialise for storage."""
        d = asdict(self)
        d["powertrain"] = str(self.powertrain)
        return d

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> ConfirmedVehicle:
        """Deserialise from storage."""
        return cls(
            vin=data["vin"],
            make=data["make"],
            model=data["model"],
            year=data.get("year"),
            powertrain=Powertrain(data.get("powertrain", "unknown")),
            variant=data.get("variant", ""),
            manually_edited=bool(data.get("manually_edited", False)),
        )

    @property
    def title(self) -> str:
        """Human readable name."""
        parts = [
            str(self.year) if self.year else "",
            self.make.title() if self.make.isupper() else self.make,
            self.model,
        ]
        return " ".join(p for p in parts if p)


def classify_powertrain(decoded: DecodedVehicle) -> tuple[Powertrain, list[str]]:
    """Derive a powertrain class from vPIC attributes.

    Returns the class and human-readable notes explaining uncertainty.  Electrification is
    only reported by vPIC for newer vehicles, so an absent value yields ``UNKNOWN`` unless the
    fuel types make the answer unambiguous.
    """
    notes: list[str] = []
    elec = decoded.electrification.lower()
    fuel1 = decoded.fuel_primary.lower()
    fuel2 = decoded.fuel_secondary.lower()
    model = f"{decoded.model} {decoded.series} {decoded.trim}".lower()

    if "plug-in" in elec or "phev" in elec:
        return Powertrain.PHEV, notes
    if "battery electric" in elec or "bev" in elec:
        return Powertrain.BEV, notes
    if "fuel cell" in elec or "fcev" in elec or "fuel cell" in fuel1:
        return Powertrain.FCEV, notes
    if "strong hybrid" in elec or "shev" in elec:
        return Powertrain.HEV, notes
    if "mild hybrid" in elec or "mhev" in elec:
        return Powertrain.MHEV, notes
    if fuel1 == "electric" and not fuel2:
        return Powertrain.BEV, notes
    if "electric" in fuel2 and fuel1 and fuel1 != "electric":
        notes.append("secondary fuel is electric: hybrid, but plug-in or not is not stated")
        return Powertrain.HEV, notes
    if "hybrid" in model or "phev" in model or "prime" in model.split():
        notes.append("hybrid indicated only by the model/trim text")
        return (Powertrain.PHEV if ("phev" in model or "prime" in model.split()) else Powertrain.HEV), notes
    if elec:
        return Powertrain.UNKNOWN, [f"unrecognised electrification level '{decoded.electrification}'"]
    if fuel1 in {
        "gasoline",
        "diesel",
        "flexible fuel vehicle (ffv)",
        "compressed natural gas (cng)",
        "liquefied petroleum gas (propane or lpg)",
    }:
        notes.append("vPIC reports no electrification data; assuming a conventional engine - confirm for hybrids")
        return Powertrain.ICE, notes
    return Powertrain.UNKNOWN, ["fuel type not reported by vPIC"]
