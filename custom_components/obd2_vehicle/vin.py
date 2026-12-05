"""VIN validation (ISO 3779 / FMVSS 115 check digit)."""

from __future__ import annotations

import re
from dataclasses import dataclass, field

_VIN_RE = re.compile(r"^[A-HJ-NPR-Z0-9]{17}$")
_TRANSLIT = {
    **{str(d): d for d in range(10)},
    **dict(zip("ABCDEFGH", range(1, 9), strict=True)),
    **dict(zip("JKLMN", range(1, 6), strict=True)),
    "P": 7,
    "R": 9,
    **dict(zip("STUVWXYZ", range(2, 10), strict=True)),
}
_WEIGHTS = (8, 7, 6, 5, 4, 3, 2, 10, 0, 9, 8, 7, 6, 5, 4, 3, 2)

# Model-year code at position 10 (cycles every 30 years; 2010-2039 shown, 1980-2009 implied)
_YEAR_CODES = "ABCDEFGHJKLMNPRSTVWXY123456789"


@dataclass(frozen=True)
class VinResult:
    """Outcome of validating a VIN."""

    vin: str
    format_ok: bool
    check_digit_applicable: bool = False
    check_digit_ok: bool | None = None
    model_year_candidates: tuple[int, ...] = ()
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)

    @property
    def valid(self) -> bool:
        """Format is valid and, where the check digit applies, it matches."""
        return self.format_ok and self.check_digit_ok is not False


def normalize_vin(raw: str) -> str:
    """Strip whitespace/dashes and upper-case."""
    return re.sub(r"[\s\-]", "", raw or "").upper()


def compute_check_digit(vin: str) -> str:
    """Return the expected check digit character for a 17-character VIN."""
    total = sum(_TRANSLIT[c] * w for c, w in zip(vin, _WEIGHTS, strict=True))
    rem = total % 11
    return "X" if rem == 10 else str(rem)


def check_digit_applies(vin: str) -> bool:
    """The check digit is mandatory for North American vehicles (WMI starts with 1-5)."""
    return bool(vin) and vin[0] in "12345"


def model_year_candidates(vin: str) -> tuple[int, ...]:
    """Possible model years from position 10 (two 30-year cycles, plausible range only)."""
    code = vin[9]
    if code not in _YEAR_CODES:
        return ()
    base = 2010 + _YEAR_CODES.index(code)
    out = [y for y in (base - 30, base) if 1980 <= y <= 2039]
    return tuple(out)


def validate_vin(raw: str) -> VinResult:
    """Validate format and (for North American VINs) the check digit."""
    vin = normalize_vin(raw)
    if len(vin) != 17:
        return VinResult(vin, False, errors=[f"VIN must be 17 characters (got {len(vin)})"])
    if not _VIN_RE.match(vin):
        return VinResult(vin, False, errors=["VIN contains invalid characters (I, O and Q are never used)"])
    applies = check_digit_applies(vin)
    ok: bool | None = None
    warnings: list[str] = []
    errors: list[str] = []
    expected = compute_check_digit(vin)
    if applies:
        ok = vin[8] == expected
        if not ok:
            errors.append(f"check digit mismatch (expected {expected}, found {vin[8]})")
    elif vin[8] != expected:
        warnings.append("check digit does not match; this is only mandatory for North American vehicles")
    return VinResult(
        vin,
        True,
        check_digit_applicable=applies,
        check_digit_ok=ok,
        model_year_candidates=model_year_candidates(vin),
        errors=errors,
        warnings=warnings,
    )
