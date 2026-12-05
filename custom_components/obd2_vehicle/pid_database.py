"""OBDb access: repository listing, generations and signal sets.

Data layout (verified against github.com/OBDb, see docs/architecture.md):

* one repository per make-model (``Toyota-RAV4``), plus ``SAEJ1979`` for standard PIDs
* ``generations.yaml``: ``generations: [{name, start_year, end_year, description}]``
* ``signalsets/v3/default.json`` and optional year-range overrides ``signalsets/v3/2012-2020.json``
* a signal set is ``{notice, ecu[], commands[], synthetics[]}``; a command is
  ``{hdr, rax, eax, cmd:{service: pid}, freq, filter{from,to,years}, dbg, signals[]}``

Nothing is bundled: all content is fetched at runtime and cached (with ETags) in Home Assistant
storage so the unauthenticated GitHub rate limit is respected.
"""

from __future__ import annotations

import json
import logging
import re
from dataclasses import dataclass, field
from datetime import UTC, datetime
from typing import Any, Protocol

import aiohttp
import yaml

from .const import OBDB_API, OBDB_CACHE_TTL, OBDB_ORG, OBDB_RAW
from .matching import Generation

_LOGGER = logging.getLogger(__name__)


class ObdbError(Exception):
    """OBDb data could not be retrieved or understood."""


class ObdbRateLimited(ObdbError):
    """GitHub's unauthenticated rate limit was hit."""


# --------------------------------------------------------------------------- data model
@dataclass
class ObdbSignal:
    """One signal inside a command."""

    id: str
    path: str
    name: str
    fmt: dict[str, Any]
    description: str = ""
    hidden: bool = False
    suggested_metric: str | None = None


@dataclass
class ObdbCommand:
    """One diagnostic request and the signals decoded from its response."""

    hdr: str
    rax: str | None
    eax: str | None
    cmd: dict[str, str]
    freq: float
    signals: list[ObdbSignal]
    filter: dict[str, Any] = field(default_factory=dict)
    debug: bool = False


@dataclass
class SignalSet:
    """Parsed ``signalsets/v3/*.json`` document."""

    repo: str
    file: str
    commands: list[ObdbCommand]
    notice: str = ""
    synthetics: int = 0
    warnings: list[str] = field(default_factory=list)

    def commands_for_year(self, year: int | None, *, include_debug: bool = False) -> list[ObdbCommand]:
        """Commands whose ``filter`` admits ``year`` (all of them when the year is unknown)."""
        out = []
        for c in self.commands:
            if c.debug and not include_debug:
                continue
            if year is not None and not filter_allows(c.filter, year):
                continue
            out.append(c)
        return out


def filter_allows(flt: dict[str, Any], year: int) -> bool:
    """Evaluate an OBDb ``filter`` ({from, to, years}) for a model year."""
    if not flt:
        return True
    lo, hi, years = flt.get("from"), flt.get("to"), flt.get("years")
    if isinstance(lo, int) and year < lo:
        return False
    if isinstance(hi, int) and year > hi:
        return False
    return not (isinstance(years, list) and years and year not in years)


# --------------------------------------------------------------------------- parsing
_COMMENT_RE = re.compile(r"^\s*//.*$", re.MULTILINE)
_TRAILING_COMMA_RE = re.compile(r",(\s*[}\]])")


def _loads_lenient(text: str) -> dict[str, Any]:
    try:
        data = json.loads(text)
    except json.JSONDecodeError:
        # tolerate // comment lines and trailing commas, which hand-edited files occasionally have
        data = json.loads(_TRAILING_COMMA_RE.sub(r"\1", _COMMENT_RE.sub("", text)))
    if not isinstance(data, dict):
        raise ValueError("signal set is not a JSON object")
    return data


def parse_signalset(repo: str, file: str, text: str) -> SignalSet:
    """Parse a signal set.  Malformed individual commands/signals are skipped with a warning."""
    try:
        doc = _loads_lenient(text)
    except (json.JSONDecodeError, ValueError) as err:
        raise ObdbError(f"{repo}/{file}: invalid JSON ({err})") from err
    ss = SignalSet(
        repo=repo,
        file=file,
        commands=[],
        notice=str(doc.get("notice", "")),
        synthetics=len(doc.get("synthetics", []) or []),
    )
    for i, raw in enumerate(doc.get("commands", []) or []):
        try:
            cmd = raw["cmd"]
            if not isinstance(cmd, dict) or not cmd:
                raise ValueError("cmd missing")
            signals = []
            for s in raw.get("signals", []) or []:
                signals.append(
                    ObdbSignal(
                        id=str(s["id"]),
                        path=str(s.get("path", "")),
                        name=str(s.get("name", s["id"])),
                        fmt=dict(s["fmt"]),
                        description=str(s.get("description", "")),
                        hidden=bool(s.get("hidden", False)),
                        suggested_metric=s.get("suggestedMetric"),
                    )
                )
            ss.commands.append(
                ObdbCommand(
                    hdr=str(raw["hdr"]),
                    rax=str(raw["rax"]) if raw.get("rax") is not None else None,
                    eax=str(raw["eax"]) if raw.get("eax") is not None else None,
                    cmd={str(k): str(v) for k, v in cmd.items()},
                    freq=float(raw.get("freq", 10)),
                    signals=signals,
                    filter=dict(raw.get("filter", {}) or {}),
                    debug=bool(raw.get("dbg", False)),
                )
            )
        except (KeyError, TypeError, ValueError) as err:
            ss.warnings.append(f"command #{i} skipped: {err}")
    return ss


def parse_generations(text: str) -> list[Generation]:
    """Parse ``generations.yaml`` (only name and year range are kept)."""
    try:
        doc = yaml.safe_load(text)
    except yaml.YAMLError as err:
        raise ObdbError(f"generations.yaml: {err}") from err
    out: list[Generation] = []
    for g in (doc or {}).get("generations", []) if isinstance(doc, dict) else []:
        if not isinstance(g, dict):
            continue
        s, e = g.get("start_year"), g.get("end_year")
        out.append(
            Generation(
                name=str(g.get("name", "")),
                start_year=int(s) if isinstance(s, int) else None,
                end_year=int(e) if isinstance(e, int) else None,
            )
        )
    return out


def choose_signalset_file(filenames: list[str], year: int | None) -> str:
    """Pick the signal set file for a year: a covering ``YYYY-YYYY.json`` override, else default."""
    if year is not None:
        for name in sorted(filenames):
            m = re.fullmatch(r"(\d{4})-(\d{4})\.json", name)
            if m and int(m.group(1)) <= year <= int(m.group(2)):
                return name
    return "default.json"


# --------------------------------------------------------------------------- client
class CacheStore(Protocol):
    """Minimal async persistent dict (backed by ``homeassistant.helpers.storage.Store``)."""

    async def async_load(self) -> dict[str, Any] | None:
        """Load."""

    async def async_save(self, data: dict[str, Any]) -> None:
        """Save."""


class ObdbClient:
    """Fetches OBDb data with ETag/TTL caching."""

    def __init__(
        self,
        session: aiohttp.ClientSession,
        store: CacheStore | None = None,
        *,
        api: str = OBDB_API,
        raw: str = OBDB_RAW,
        org: str = OBDB_ORG,
    ) -> None:
        self._session = session
        self._store = store
        self._api = api.rstrip("/")
        self._raw = raw.rstrip("/")
        self._org = org
        self._cache: dict[str, Any] | None = None
        self.stale_used = False  # True when a failed refresh fell back to stale cache

    # ---- cache helpers
    async def _load(self) -> dict[str, Any]:
        if self._cache is None:
            self._cache = (await self._store.async_load()) if self._store else None
            if not isinstance(self._cache, dict):
                self._cache = {}
        return self._cache

    async def _persist(self) -> None:
        if self._store and self._cache is not None:
            await self._store.async_save(self._cache)

    @staticmethod
    def _fresh(entry: dict[str, Any]) -> bool:
        try:
            ts = datetime.fromisoformat(entry["ts"])
        except (KeyError, ValueError):
            return False
        return datetime.now(UTC) - ts < OBDB_CACHE_TTL

    async def clear_cache(self) -> None:
        """Forget everything (options flow: refresh database)."""
        self._cache = {}
        await self._persist()

    async def _get(self, key: str, url: str, *, params: dict[str, str] | None = None) -> tuple[str, bool]:
        """GET with TTL + ETag cache.  Returns (text, from_stale_cache)."""
        cache = await self._load()
        entry = cache.get(key)
        if entry and self._fresh(entry):
            return entry["body"], False
        headers = {"Accept": "application/vnd.github+json" if url.startswith(self._api) else "*/*"}
        if entry and entry.get("etag"):
            headers["If-None-Match"] = entry["etag"]
        try:
            async with self._session.get(
                url, params=params, headers=headers, timeout=aiohttp.ClientTimeout(total=30)
            ) as resp:
                if resp.status == 304 and entry:
                    entry["ts"] = datetime.now(UTC).isoformat()
                    await self._persist()
                    return entry["body"], False
                if resp.status in (403, 429):
                    remaining = resp.headers.get("X-RateLimit-Remaining")
                    if resp.status == 429 or remaining == "0":
                        raise ObdbRateLimited("GitHub rate limit reached; try again later")
                if resp.status != 200:
                    raise ObdbError(f"{url}: HTTP {resp.status}")
                body = await resp.text()
                cache[key] = {
                    "body": body,
                    "etag": resp.headers.get("ETag"),
                    "ts": datetime.now(UTC).isoformat(),
                }
                await self._persist()
                return body, False
        except (aiohttp.ClientError, TimeoutError, ObdbError) as err:
            if entry:  # fall back to stale data rather than failing the whole flow
                _LOGGER.warning("OBDb refresh failed (%s); using cached data", err)
                self.stale_used = True
                return entry["body"], True
            if isinstance(err, ObdbError):
                raise
            raise ObdbError(f"could not reach {url}: {err}") from err

    # ---- API
    async def list_repos(self) -> list[str]:
        """Names of all vehicle repositories (excluding dot-repositories)."""
        names: list[str] = []
        branches: dict[str, str] = {}
        page = 1
        while page <= 10:
            body, _ = await self._get(
                f"repos:{page}",
                f"{self._api}/orgs/{self._org}/repos",
                params={"per_page": "100", "page": str(page)},
            )
            try:
                items = json.loads(body)
            except json.JSONDecodeError as err:
                raise ObdbError("repository listing is not valid JSON") from err
            if not isinstance(items, list):
                raise ObdbError("unexpected repository listing")
            for it in items:
                if isinstance(it, dict) and isinstance(it.get("name"), str):
                    if it["name"].startswith("."):
                        continue
                    names.append(it["name"])
                    branches[it["name"]] = it.get("default_branch") or "main"
            if len(items) < 100:
                break
            page += 1
        cache = await self._load()
        cache["branches"] = branches
        await self._persist()
        return sorted(set(names))

    async def _branch(self, repo: str) -> str:
        cache = await self._load()
        return (cache.get("branches") or {}).get(repo, "main")

    async def get_generations(self, repo: str) -> list[Generation]:
        """Documented generations for a repo (empty when the file is absent)."""
        branch = await self._branch(repo)
        try:
            text, _ = await self._get(f"gen:{repo}", f"{self._raw}/{self._org}/{repo}/{branch}/generations.yaml")
        except ObdbRateLimited:
            raise
        except ObdbError:
            return []
        return parse_generations(text)

    async def get_signalset(self, repo: str, year: int | None) -> SignalSet:
        """Signal set applicable to ``year`` (year-specific override file when one covers it)."""
        branch = await self._branch(repo)
        files = ["default.json"]
        if year is not None:
            try:
                body, _ = await self._get(f"ls:{repo}", f"{self._api}/repos/{self._org}/{repo}/contents/signalsets/v3")
                listing = json.loads(body)
                if isinstance(listing, list):
                    files = [str(i["name"]) for i in listing if isinstance(i, dict) and "name" in i]
            except ObdbRateLimited:
                raise
            except (ObdbError, json.JSONDecodeError, KeyError) as err:
                _LOGGER.debug("could not list signalsets for %s: %s", repo, err)
        fname = choose_signalset_file(files, year)
        text, _ = await self._get(
            f"ss:{repo}:{fname}", f"{self._raw}/{self._org}/{repo}/{branch}/signalsets/v3/{fname}"
        )
        return parse_signalset(repo, fname, text)
