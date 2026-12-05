"""Vehicle -> OBDb repository matching.

OBDb has one repository per make/model (``Toyota-RAV4``) and no explicit powertrain dimension,
except where the repository name itself encodes a variant (``Ford-F-150-Lightning``,
``Kia-Sportage-HEV``).  This module therefore:

* normalises names and applies make aliases (no fuzzy string distance is ever used),
* derives the powertrain a repository *names*, if any,
* compares that with the powertrain the user confirmed,
* checks year coverage against the repository's documented generations when known,
* and grades every candidate with a :class:`MatchQuality`.

Only ``EXACT`` and ``HIGH`` matches may be pre-selected; anything else needs an explicit
acknowledgement from the user.  A generic match is never presented as exact.
"""

from __future__ import annotations

import re
import unicodedata
from dataclasses import dataclass, field
from enum import StrEnum

from .const import OBDB_GENERIC_REPO
from .vehicle import ELECTRIFIED, ConfirmedVehicle, Powertrain


class MatchQuality(StrEnum):
    """How much the match can be trusted."""

    EXACT = "exact"  # make+model equal, powertrain decisive, year covered
    HIGH = "high"  # equal make/model, powertrain compatible, year not fully verifiable
    PARTIAL = "partial"  # repository is generic for the model; variant/year unverified
    AMBIGUOUS = "ambiguous"  # several equally plausible repositories
    GENERIC = "generic"  # standard SAE J1979 fallback, not vehicle specific
    MANUAL = "manual"  # picked by the user outside the suggestions
    NONE = "none"


SUGGESTABLE = {MatchQuality.EXACT, MatchQuality.HIGH}

_MAKE_ALIASES = {
    "vw": "volkswagen",
    "chevy": "chevrolet",
    "mercedes": "mercedesbenz",
    "mercedesbenzusa": "mercedesbenz",
    "daimler": "mercedesbenz",
    "vauxhall": "vauxhallopel",
    "opel": "vauxhallopel",
    "landrover": "landrover",
    "rangerover": "landrover",
    "mini": "mini",
    "gm": "gm",
}

# repository-name tokens that name a powertrain variant
_TOKEN_CLASS = {
    "hybrid": Powertrain.HEV,
    "hev": Powertrain.HEV,
    "phev": Powertrain.PHEV,
    "prime": Powertrain.PHEV,
    "plugin": Powertrain.PHEV,
    "ev": Powertrain.BEV,
    "bev": Powertrain.BEV,
    "electric": Powertrain.BEV,
    "lightning": Powertrain.BEV,
    "recharge": Powertrain.BEV,
    "etron": Powertrain.BEV,
    "euv": Powertrain.BEV,
    "e": Powertrain.BEV,
    "fcev": Powertrain.FCEV,
}
_VARIANT_WORDS = set(_TOKEN_CLASS) | {"plug", "in", "e-tron"}


def norm(text: str) -> str:
    """Lower-case, strip accents and every non-alphanumeric character."""
    text = unicodedata.normalize("NFKD", text or "")
    text = "".join(c for c in text if not unicodedata.combining(c))
    return re.sub(r"[^a-z0-9]", "", text.lower())


def canon_make(text: str) -> str:
    """Canonical comparable form of a make name."""
    n = norm(text)
    return _MAKE_ALIASES.get(n, n)


def _tokens(text: str) -> list[str]:
    return [t for t in re.split(r"[^a-z0-9]+", unicodedata.normalize("NFKD", text).lower()) if t]


@dataclass(frozen=True)
class Generation:
    """A documented model generation from ``generations.yaml``."""

    name: str
    start_year: int | None
    end_year: int | None

    def covers(self, year: int) -> bool:
        """True when ``year`` lies in this generation (open ended if no end year)."""
        return (self.start_year is None or year >= self.start_year) and (self.end_year is None or year <= self.end_year)


@dataclass
class Candidate:
    """One repository considered for a vehicle."""

    repo: str
    quality: MatchQuality
    model_part: str = ""
    repo_powertrain: Powertrain | None = None  # powertrain named by the repo, None = unspecified
    year_covered: bool | None = None  # None = unknown
    reasons: list[str] = field(default_factory=list)

    @property
    def needs_acknowledgement(self) -> bool:
        """True unless the match is strong enough to be suggested without extra consent."""
        return self.quality not in SUGGESTABLE


@dataclass
class MatchResult:
    """All candidates for a vehicle plus an explanation for the user."""

    vehicle: ConfirmedVehicle
    candidates: list[Candidate]
    rejected: list[Candidate] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)

    @property
    def suggested(self) -> Candidate | None:
        """The pre-selected candidate: only a single strong, unambiguous match qualifies."""
        strong = [c for c in self.candidates if c.quality in SUGGESTABLE]
        if len(strong) == 1:
            return strong[0]
        return None

    @property
    def ambiguous(self) -> bool:
        """More than one repository is equally plausible."""
        return len([c for c in self.candidates if c.quality in SUGGESTABLE]) > 1 or any(
            c.quality is MatchQuality.AMBIGUOUS for c in self.candidates
        )


def split_repo(repo: str, make: str) -> str | None:
    """Return the model part of ``repo`` if its make part matches ``make``, else None."""
    parts = repo.split("-")
    target = canon_make(make)
    if not target:
        return None
    for i in range(len(parts) - 1, 0, -1):  # longest make prefix first ("Mercedes-Benz" before "Mercedes")
        if canon_make("-".join(parts[:i])) == target:
            return "-".join(parts[i:])
    return None


def repo_powertrain(model_part: str) -> Powertrain | None:
    """Powertrain explicitly named by a repository's model part, if any."""
    found: set[Powertrain] = set()
    toks = _tokens(model_part)
    for i, t in enumerate(toks):
        cls = _TOKEN_CLASS.get(t)
        if cls is None:
            continue
        # a lone "e" is only a variant marker at the very end ("Corsa-e") or before a digit model ("E-C4")
        if t == "e" and not (i == len(toks) - 1 or (i == 0 and len(toks) > 1)):
            continue
        found.add(cls)
    if len(found) == 1:
        return next(iter(found))
    return None  # nothing named, or contradictory tokens


def _model_relation(vehicle_model: str, repo_model: str) -> str | None:
    """How the repo model relates to the vehicle's: equal / variant_of / family_of / None."""
    v, r = norm(vehicle_model), norm(repo_model)
    if not v or not r:
        return None
    if v == r:
        return "equal"
    if r.startswith(v):
        rest_tokens = _tokens(repo_model)
        v_tokens = _tokens(vehicle_model)
        extra = rest_tokens[len(v_tokens) :] if rest_tokens[: len(v_tokens)] == v_tokens else []
        if extra and all(t in _VARIANT_WORDS for t in extra):
            return "variant_of"
        return None
    if v.startswith(r):
        return "family_of"
    return None


def _powertrain_compat(vehicle: Powertrain, repo: Powertrain | None) -> bool | None:
    """True/False when decidable, None when the repo is silent about its powertrain."""
    if repo is None:
        return None
    if vehicle is Powertrain.UNKNOWN:
        return None
    if vehicle is Powertrain.MHEV:
        vehicle = Powertrain.ICE
    return vehicle == repo


def match_vehicle(
    vehicle: ConfirmedVehicle,
    repos: list[str],
    generations: dict[str, list[Generation]] | None = None,
) -> MatchResult:
    """Rate OBDb repositories for the confirmed vehicle."""
    generations = generations or {}
    result = MatchResult(vehicle=vehicle, candidates=[])
    pt = vehicle.powertrain

    rows: list[tuple[str, str, str]] = []  # (repo, model_part, relation)
    for repo in repos:
        if repo.startswith(".") or repo == OBDB_GENERIC_REPO:
            continue
        model_part = split_repo(repo, vehicle.make)
        if model_part is None:
            continue
        rel = _model_relation(vehicle.model, model_part)
        if rel is not None:
            rows.append((repo, model_part, rel))

    if not rows:
        result.notes.append(
            f"No OBDb repository exists for {vehicle.make} {vehicle.model}."
            if vehicle.make and vehicle.model
            else "Make/model are missing, so no vehicle-specific repository can be selected."
        )

    # Does a repo exist that *names* a powertrain, and one that is unspecified?
    named = [(repo, mp) for repo, mp, _ in rows if repo_powertrain(mp) is not None]
    unspecified = [(repo, mp) for repo, mp, _ in rows if repo_powertrain(mp) is None]

    for repo, model_part, rel in rows:
        rp = repo_powertrain(model_part)
        compat = _powertrain_compat(pt, rp)
        cand = Candidate(repo=repo, quality=MatchQuality.NONE, model_part=model_part, repo_powertrain=rp)
        r = cand.reasons

        if compat is False:
            r.append(
                f"repository is for the {rp.value.upper() if rp else ''} variant but the confirmed "
                f"powertrain is {pt.value.upper()}"
            )
            result.rejected.append(cand)
            continue

        # base quality from model relation + powertrain evidence
        if rel == "equal":
            r.append("make and model match exactly")
        elif rel == "variant_of":
            r.append(f"repository '{repo}' is a named variant of {vehicle.model}")
        else:
            r.append(f"repository '{repo}' covers a broader model family than '{vehicle.model}'")

        if compat is True:
            quality = MatchQuality.EXACT if rel in ("equal", "variant_of") else MatchQuality.HIGH
            r.append(f"powertrain {pt.value.upper()} matches the repository variant")
        elif rp is None:  # repository silent about powertrain
            if pt in (Powertrain.ICE, Powertrain.MHEV):
                quality = MatchQuality.EXACT if rel == "equal" else MatchQuality.HIGH
                r.append("repository does not name a variant; conventional engine assumed")
                if named:
                    r.append("note: variant repositories exist for this model, none apply to a conventional engine")
            elif pt is Powertrain.BEV and not named and rel == "equal":
                quality = MatchQuality.HIGH
                r.append("no other variants of this model exist in OBDb; vehicle is battery electric")
            elif pt in ELECTRIFIED:
                quality = MatchQuality.PARTIAL
                r.append(
                    f"repository does not distinguish powertrains; it may cover conventional "
                    f"variants and not every {pt.value.upper()} signal"
                )
            else:  # unknown powertrain
                quality = MatchQuality.PARTIAL if not named else MatchQuality.AMBIGUOUS
                r.append(
                    "powertrain not confirmed"
                    + ("; variant repositories exist, so this could be the wrong one" if named else "")
                )
        else:  # repo names a powertrain, vehicle powertrain unknown
            quality = MatchQuality.AMBIGUOUS
            r.append(f"repository is for the {rp.value.upper()} variant; vehicle powertrain is unconfirmed")

        if rel == "family_of" and quality in (MatchQuality.EXACT,):
            quality = MatchQuality.HIGH

        # year coverage
        gens = generations.get(repo)
        if vehicle.year is None:
            cand.year_covered = None
            r.append("model year unknown")
            quality = _cap(quality, MatchQuality.PARTIAL)
        elif gens:
            cand.year_covered = any(g.covers(vehicle.year) for g in gens)
            if cand.year_covered:
                r.append(f"{vehicle.year} falls within a documented generation")
            else:
                lo = min((g.start_year for g in gens if g.start_year), default=None)
                hi = max((g.end_year or 9999 for g in gens), default=None)
                r.append(f"no documented generation covers {vehicle.year} (repository documents {lo}-{hi})")
                quality = _cap(quality, MatchQuality.PARTIAL)
        else:
            cand.year_covered = None
            r.append("repository documents no generations: year coverage cannot be verified")
            quality = _cap(quality, MatchQuality.HIGH)

        cand.quality = quality
        result.candidates.append(cand)

    # Several repositories graded equally strong -> the user must choose.
    strong = [c for c in result.candidates if c.quality in SUGGESTABLE]
    if len(strong) > 1:
        top = max(strong, key=lambda c: _rank(c.quality))
        for c in strong:
            if _rank(c.quality) == _rank(top.quality):
                c.reasons.append("several equally good repositories were found")
                c.quality = MatchQuality.AMBIGUOUS
    result.candidates.sort(key=lambda c: (-_rank(c.quality), c.repo))

    if (
        pt in ELECTRIFIED
        and result.candidates
        and not any(c.repo_powertrain == pt for c in result.candidates)
        and unspecified
    ):
        result.notes.append(
            f"OBDb has no {pt.value.upper()}-specific repository for this model; the generic one is "
            "offered but is not confirmed to contain every signal for your variant."
        )

    result.candidates.append(
        Candidate(
            repo=OBDB_GENERIC_REPO,
            quality=MatchQuality.GENERIC,
            reasons=[
                "standard SAE J1979 (OBD-II) parameters supported by most vehicles; "
                "not vehicle specific and not every PID is available on every vehicle"
            ],
        )
    )
    return result


def list_make_repos(vehicle: ConfirmedVehicle, repos: list[str]) -> list[str]:
    """All repositories for the vehicle's make (for manual selection)."""
    return sorted(
        r for r in repos if not r.startswith(".") and r != OBDB_GENERIC_REPO and split_repo(r, vehicle.make) is not None
    )


_RANK = {
    MatchQuality.EXACT: 5,
    MatchQuality.HIGH: 4,
    MatchQuality.PARTIAL: 3,
    MatchQuality.AMBIGUOUS: 2,
    MatchQuality.MANUAL: 2,
    MatchQuality.GENERIC: 1,
    MatchQuality.NONE: 0,
}


def _rank(q: MatchQuality) -> int:
    return _RANK[q]


def _cap(q: MatchQuality, ceiling: MatchQuality) -> MatchQuality:
    return q if _rank(q) <= _rank(ceiling) else ceiling
