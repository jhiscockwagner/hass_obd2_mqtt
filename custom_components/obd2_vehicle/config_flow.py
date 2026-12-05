"""Config and options flows.

Setup sequence (docs/architecture.md):

1. device       - host (+ optional credentials), verified through ``GET /info``
2. vin          - VIN from the vehicle (or typed), validated (ISO 3779 check digit)
3. (decode)     - NHTSA vPIC decode; failures degrade to manual entry
4. vehicle      - user confirms/corrects the identity (kept separate from the raw decode)
5. source       - OBDb repository candidates graded by match quality; uncertain ones need consent
6. pids         - choose signal groups
7. deliver      - push to the device (dry run first), verify the acknowledgement, retry on failure
"""

from __future__ import annotations

import logging
from collections.abc import Callable
from typing import TYPE_CHECKING, Any

try:  # Home Assistant 2026.10+ validates flow schemas with probatio (voluptuous-compatible)
    import probatio as vol
except ImportError:  # pragma: no cover - older Home Assistant
    import voluptuous as vol  # type: ignore[no-redef,unused-ignore]
from homeassistant.config_entries import ConfigEntry, ConfigFlow, ConfigFlowResult, OptionsFlow
from homeassistant.core import callback
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.selector import (
    BooleanSelector,
    NumberSelector,
    NumberSelectorConfig,
    NumberSelectorMode,
    SelectOptionDict,
    SelectSelector,
    SelectSelectorConfig,
    SelectSelectorMode,
    TextSelector,
    TextSelectorConfig,
    TextSelectorType,
)
from homeassistant.helpers.service_info.zeroconf import ZeroconfServiceInfo
from homeassistant.helpers.storage import Store

from .const import (
    CONF_ACK_UNCERTAIN,
    CONF_CONFIRMED_VEHICLE,
    CONF_DECODED_VEHICLE,
    CONF_DEVICE_ID,
    CONF_HOST,
    CONF_PASSWORD,
    CONF_PID_SOURCE,
    CONF_PORT,
    CONF_SELECTED_GROUPS,
    CONF_USERNAME,
    CONF_VIN,
    DEFAULT_PORT,
    DOMAIN,
    MAX_DEVICE_PIDS,
    OBDB_GENERIC_REPO,
    STORAGE_VERSION,
)
from .device_client import (
    DeviceAuthError,
    DeviceClient,
    DeviceError,
    DeviceIncompatible,
    DeviceRejected,
    DeviceUnreachable,
)
from .matching import Candidate, Generation, MatchQuality, MatchResult, list_make_repos, match_vehicle
from .nhtsa import NhtsaClient, NhtsaError
from .pid_database import ObdbClient, ObdbError, ObdbRateLimited
from .pid_translate import TranslationResult, build_device_config, default_groups, select_groups, translate
from .vehicle import ConfirmedVehicle, DecodedVehicle, Powertrain, classify_powertrain
from .vin import validate_vin

_LOGGER = logging.getLogger(__name__)

_POWERTRAIN_OPTIONS = [
    SelectOptionDict(value=p.value, label=label)
    for p, label in (
        (Powertrain.ICE, "Combustion engine"),
        (Powertrain.MHEV, "Mild hybrid (48 V)"),
        (Powertrain.HEV, "Hybrid (HEV)"),
        (Powertrain.PHEV, "Plug-in hybrid (PHEV)"),
        (Powertrain.BEV, "Battery electric (BEV)"),
        (Powertrain.FCEV, "Fuel cell (FCEV)"),
        (Powertrain.UNKNOWN, "Unknown"),
    )
]


def _text(type: TextSelectorType | None = None) -> TextSelector:
    return TextSelector(TextSelectorConfig(type=type) if type else TextSelectorConfig())


class _VehicleSetupMixin:
    """Steps shared by the config flow and the options flow (vehicle -> source -> pids -> deliver)."""

    hass: Any  # provided by the flow base class
    if TYPE_CHECKING:  # provided by the flow base classes
        async_show_form: Callable[..., ConfigFlowResult]
        async_abort: Callable[..., ConfigFlowResult]

    # state
    _client: DeviceClient
    _device_info: dict[str, Any]
    _vin: str = ""
    _vin_warnings: list[str]
    _decoded: DecodedVehicle | None = None
    _decode_note: str = ""
    _confirmed: ConfirmedVehicle | None = None
    _match: MatchResult | None = None
    _repo: str = ""
    _repo_quality: MatchQuality = MatchQuality.NONE
    _translation: TranslationResult | None = None
    _groups: list[str]
    _pids: list[dict[str, Any]]
    _deliver_error: str = ""
    _obdb: ObdbClient | None = None
    _apply_defaults_next: bool = False

    # ---- hooks implemented by the concrete flows
    async def _finish(self, ack: dict[str, Any]) -> ConfigFlowResult:  # pragma: no cover
        raise NotImplementedError

    def _obdb_client(self) -> ObdbClient:
        if self._obdb is None:
            store = Store[dict[str, Any]](self.hass, STORAGE_VERSION, f"{DOMAIN}_obdb_cache")
            self._obdb = ObdbClient(async_get_clientsession(self.hass), store)
        return self._obdb

    # ---- VIN
    async def async_step_vin(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Obtain and validate the VIN."""
        errors: dict[str, str] = {}
        suggested = self._vin
        if user_input is None and not suggested:
            try:
                veh = await self._client.get_vehicle()
                suggested = str(veh.get("vin") or "")
            except DeviceError:
                suggested = ""
        if user_input is not None:
            if user_input.get("reread"):
                try:
                    await self._client.request_vin_read()
                except DeviceError:
                    errors["base"] = "cannot_connect"
                return self._vin_form(user_input.get(CONF_VIN, ""), errors)
            result = validate_vin(user_input[CONF_VIN])
            if not result.format_ok:
                errors[CONF_VIN] = "invalid_vin"
            elif not result.valid and not user_input.get("accept_check_digit"):
                errors[CONF_VIN] = "vin_check_digit"
            if not errors:
                self._vin = result.vin
                self._vin_warnings = result.warnings
                return await self.async_step_decode()
            suggested = user_input[CONF_VIN]
        return self._vin_form(suggested, errors)

    def _vin_form(self, suggested: str, errors: dict[str, str]) -> ConfigFlowResult:
        return self.async_show_form(
            step_id="vin",
            data_schema=vol.Schema(
                {
                    vol.Required(CONF_VIN, default=suggested): _text(),
                    vol.Optional("accept_check_digit", default=False): BooleanSelector(),
                    vol.Optional("reread", default=False): BooleanSelector(),
                }
            ),
            errors=errors,
            description_placeholders={
                "device_vin": suggested or "not read yet",
            },
        )

    # ---- NHTSA decode (no form of its own)
    async def async_step_decode(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Decode the VIN with NHTSA vPIC; never blocks setup if vPIC is unavailable."""
        client = NhtsaClient(async_get_clientsession(self.hass))
        self._decode_note = ""
        try:
            self._decoded = await client.decode(self._vin)
        except NhtsaError as err:
            _LOGGER.warning("NHTSA decode failed: %s", err)
            self._decoded = DecodedVehicle(vin=self._vin)
            self._decode_note = f"The NHTSA decoder could not be used ({err}). Enter the vehicle manually."
        return await self.async_step_vehicle()

    # ---- confirm / correct the identity
    def _decode_summary(self) -> tuple[str, str]:
        d = self._decoded
        assert d is not None
        lines = [
            f"Make: {d.make or '—'}",
            f"Model: {d.model or '—'}" + (f" ({d.series})" if d.series else ""),
            f"Model year: {d.model_year or '—'}",
            f"Trim: {d.trim or '—'}",
            f"Engine: {' '.join(x for x in (d.displacement_l and d.displacement_l + ' L', d.engine_cylinders and d.engine_cylinders + ' cyl', d.engine_model) if x) or '—'}",
            f"Fuel: {d.fuel_primary or '—'}" + (f" + {d.fuel_secondary}" if d.fuel_secondary else ""),
            f"Electrification: {d.electrification or '—'}",
            f"Drive: {d.drive_type or '—'}",
            f"Body: {d.body_class or '—'}",
        ]
        notes: list[str] = list(getattr(self, "_vin_warnings", []))
        if self._decode_note:
            notes.append(self._decode_note)
        elif not d.decode_ok:
            notes.append(
                f"vPIC reported: {d.error_text or 'incomplete result'} (codes {', '.join(d.error_codes) or 'n/a'})."
            )
        if not d.has_identity and not self._decode_note:
            notes.append("vPIC did not return both make and model: fill them in.")
        _, pt_notes = classify_powertrain(d)
        notes.extend(pt_notes)
        return "\n".join(f"- {line}" for line in lines), "\n".join(f"- {n}" for n in notes) or "- none"

    async def async_step_vehicle(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Show the decoded vehicle and let the user confirm or correct every field."""
        d = self._decoded
        assert d is not None
        errors: dict[str, str] = {}
        default_pt, _ = classify_powertrain(d)
        if user_input is not None:
            make = user_input["make"].strip()
            model = user_input["model"].strip()
            year = int(user_input["year"]) if user_input.get("year") else None
            if not make or not model:
                errors["base"] = "vehicle_incomplete"
            elif year is not None and not 1980 <= year <= 2100:
                errors["year"] = "invalid_year"
            else:
                pt = Powertrain(user_input["powertrain"])
                edited = (
                    make.lower() != d.make.lower()
                    or model.lower() != d.model.lower()
                    or year != d.model_year
                    or pt != default_pt
                )
                self._confirmed = ConfirmedVehicle(
                    vin=self._vin,
                    make=make,
                    model=model,
                    year=year,
                    powertrain=pt,
                    variant=user_input.get("variant", "").strip(),
                    manually_edited=edited,
                )
                return await self.async_step_source()
        summary, notes = self._decode_summary()
        prefill = user_input or {}
        return self.async_show_form(
            step_id="vehicle",
            data_schema=vol.Schema(
                {
                    vol.Required(
                        "make", default=prefill.get("make", d.make.title() if d.make.isupper() else d.make)
                    ): _text(),
                    vol.Required("model", default=prefill.get("model", d.model)): _text(),
                    vol.Optional("year", default=prefill.get("year", d.model_year or vol.UNDEFINED)): NumberSelector(
                        NumberSelectorConfig(min=1980, max=2100, step=1, mode=NumberSelectorMode.BOX)
                    ),
                    vol.Required("powertrain", default=prefill.get("powertrain", default_pt.value)): SelectSelector(
                        SelectSelectorConfig(options=_POWERTRAIN_OPTIONS, mode=SelectSelectorMode.DROPDOWN)
                    ),
                    vol.Optional("variant", default=prefill.get("variant", d.trim)): _text(),
                }
            ),
            errors=errors,
            description_placeholders={"decoded": summary, "notes": notes, "vin": self._vin},
        )

    # ---- choose the PID source
    async def async_step_source(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Rate OBDb repositories for the confirmed vehicle and let the user choose."""
        assert self._confirmed is not None
        errors: dict[str, str] = {}
        obdb = self._obdb_client()
        try:
            repos = await obdb.list_repos()
        except ObdbRateLimited:
            return self.async_abort(reason="obdb_rate_limited")
        except ObdbError as err:
            _LOGGER.warning("OBDb unavailable: %s", err)
            return self.async_abort(reason="obdb_unavailable")
        if self._match is None or user_input is None:
            gens: dict[str, list[Generation]] = {}
            first = match_vehicle(self._confirmed, repos)
            for top in first.candidates[:4]:
                if top.repo != OBDB_GENERIC_REPO:
                    try:
                        gens[top.repo] = await obdb.get_generations(top.repo)
                    except ObdbRateLimited:
                        break
            self._match = match_vehicle(self._confirmed, repos, gens)
        match = self._match
        by_repo: dict[str, Candidate] = {c.repo: c for c in match.candidates}

        if user_input is not None:
            choice = user_input["source"]
            if choice == "__manual__":
                return await self.async_step_source_manual()
            cand = by_repo.get(choice)
            if cand is None:
                errors["source"] = "unknown_source"
            elif cand.needs_acknowledgement and not user_input.get(CONF_ACK_UNCERTAIN):
                errors[CONF_ACK_UNCERTAIN] = "acknowledge_required"
            else:
                self._repo, self._repo_quality = cand.repo, cand.quality
                return await self.async_step_pids()

        options = [SelectOptionDict(value=c.repo, label=f"{c.repo} — {c.quality.value}") for c in match.candidates]
        options.append(SelectOptionDict(value="__manual__", label="Another repository for this make…"))
        suggested = match.suggested
        default = suggested.repo if suggested else (match.candidates[0].repo if match.candidates else OBDB_GENERIC_REPO)
        explanation = "\n".join(
            f"- **{c.repo}** ({c.quality.value}): " + "; ".join(c.reasons) for c in match.candidates
        )
        if match.rejected:
            explanation += "\n\nExcluded (wrong variant): " + ", ".join(f"{c.repo}" for c in match.rejected)
        if match.notes:
            explanation += "\n\n" + " ".join(match.notes)
        if match.ambiguous:
            explanation += "\n\n**More than one repository fits; please choose.**"
        return self.async_show_form(
            step_id="source",
            data_schema=vol.Schema(
                {
                    vol.Required("source", default=default): SelectSelector(
                        SelectSelectorConfig(options=options, mode=SelectSelectorMode.LIST)
                    ),
                    vol.Optional(CONF_ACK_UNCERTAIN, default=False): BooleanSelector(),
                }
            ),
            errors=errors,
            description_placeholders={
                "vehicle": self._confirmed.title,
                "explanation": explanation or "No candidates.",
            },
        )

    async def async_step_source_manual(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Pick any repository of the same make (always treated as an unverified match)."""
        assert self._confirmed is not None
        repos = list_make_repos(self._confirmed, await self._obdb_client().list_repos())
        if user_input is not None:
            if user_input["repo"] in repos and user_input.get(CONF_ACK_UNCERTAIN):
                self._repo, self._repo_quality = user_input["repo"], MatchQuality.MANUAL
                return await self.async_step_pids()
            return self.async_show_form(
                step_id="source_manual",
                data_schema=self._manual_schema(repos),
                errors={CONF_ACK_UNCERTAIN: "acknowledge_required"},
            )
        if not repos:
            return self.async_abort(reason="no_repos_for_make")
        return self.async_show_form(step_id="source_manual", data_schema=self._manual_schema(repos))

    @staticmethod
    def _manual_schema(repos: list[str]) -> vol.Schema:
        return vol.Schema(
            {
                vol.Required("repo"): SelectSelector(
                    SelectSelectorConfig(options=repos, mode=SelectSelectorMode.DROPDOWN)
                ),
                vol.Optional(CONF_ACK_UNCERTAIN, default=False): BooleanSelector(),
            }
        )

    # ---- choose signal groups
    async def async_step_pids(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Choose which groups of signals to deliver to the device."""
        assert self._confirmed is not None
        errors: dict[str, str] = {}
        if self._translation is None:
            try:
                ss = await self._obdb_client().get_signalset(self._repo, self._confirmed.year)
            except ObdbRateLimited:
                return self.async_abort(reason="obdb_rate_limited")
            except ObdbError as err:
                _LOGGER.warning("signal set unavailable: %s", err)
                return self.async_abort(reason="obdb_unavailable")
            self._translation = translate(ss, self._confirmed.year)
        tr = self._translation
        if not tr.pids:
            return self.async_abort(reason="no_signals")
        if user_input is not None:
            chosen = set(user_input[CONF_SELECTED_GROUPS])
            pids = select_groups(tr, chosen)
            if not pids:
                errors[CONF_SELECTED_GROUPS] = "nothing_selected"
            elif len(pids) > MAX_DEVICE_PIDS:
                errors[CONF_SELECTED_GROUPS] = "too_many_pids"
            else:
                self._groups = sorted(chosen)
                self._pids = pids
                return await self.async_step_deliver()
        defaults = default_groups(tr)
        options = [SelectOptionDict(value=g, label=f"{g or '(ungrouped)'} ({n})") for g, n in sorted(tr.groups.items())]
        dropped = f"{len(tr.dropped)} signal(s) cannot be used on the device" if tr.dropped else "none"
        return self.async_show_form(
            step_id="pids",
            data_schema=vol.Schema(
                {
                    vol.Required(
                        CONF_SELECTED_GROUPS, default=user_input[CONF_SELECTED_GROUPS] if user_input else defaults
                    ): SelectSelector(
                        SelectSelectorConfig(options=options, multiple=True, mode=SelectSelectorMode.LIST)
                    ),
                }
            ),
            errors=errors,
            description_placeholders={
                "repo": self._repo,
                "total": str(len(tr.pids)),
                "limit": str(MAX_DEVICE_PIDS),
                "dropped": dropped,
            },
        )

    # ---- deliver
    async def async_step_deliver(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Push to the device; keep the previous device configuration on any failure."""
        assert self._confirmed is not None
        if user_input is not None and user_input.get("action") == "back":
            return await self.async_step_pids()
        config = build_device_config(self._confirmed, f"obdb:{self._repo}", self._repo_quality.value, self._pids)
        try:
            await self._client.push_config(config, dry_run=True)
            ack = await self._client.push_config(config, apply_defaults=self._apply_defaults_next)
        except DeviceRejected as err:
            self._deliver_error = _format_rejection(err)
        except DeviceUnreachable as err:
            self._deliver_error = f"device unreachable: {err}"
        except DeviceAuthError:
            self._deliver_error = "authentication failed"
        except DeviceError as err:
            self._deliver_error = str(err)
        else:
            self._deliver_error = ""
            return await self._finish(ack)
        return self.async_show_form(
            step_id="deliver",
            data_schema=vol.Schema(
                {
                    vol.Required("action", default="retry"): SelectSelector(
                        SelectSelectorConfig(
                            options=[
                                SelectOptionDict(value="retry", label="Try again"),
                                SelectOptionDict(value="back", label="Change signal selection"),
                            ],
                            mode=SelectSelectorMode.LIST,
                        )
                    )
                }
            ),
            errors={"base": "delivery_failed"},
            description_placeholders={"error": self._deliver_error},
        )

    def _entry_options(self) -> dict[str, Any]:
        assert self._confirmed is not None and self._decoded is not None
        return {
            CONF_DECODED_VEHICLE: self._decoded.to_dict(),
            CONF_CONFIRMED_VEHICLE: self._confirmed.to_dict(),
            CONF_PID_SOURCE: {"repo": self._repo, "quality": self._repo_quality.value, "year": self._confirmed.year},
            CONF_SELECTED_GROUPS: self._groups,
        }


def _format_rejection(err: DeviceRejected) -> str:
    msg = f"{err.code}: {err.message}"
    if err.details:
        msg += " — " + "; ".join(f"{d.get('path', '')}: {d.get('message', '')}" for d in err.details[:5])
    return msg


class ObdConfigFlow(_VehicleSetupMixin, ConfigFlow, domain=DOMAIN):
    """Initial setup."""

    VERSION = 1

    def __init__(self) -> None:
        self._host = ""
        self._port = DEFAULT_PORT
        self._username: str | None = None
        self._password: str | None = None
        self._groups = []
        self._pids = []
        self._vin_warnings = []
        self._reauth_entry: ConfigEntry | None = None

    # ---- device
    async def _connect(
        self, host: str, port: int, username: str | None, password: str | None
    ) -> tuple[dict[str, Any] | None, str | None]:
        client = DeviceClient(async_get_clientsession(self.hass), host, port, username, password)
        try:
            info = await client.get_info()
        except DeviceAuthError:
            return None, "invalid_auth"
        except DeviceIncompatible:
            return None, "incompatible_device"
        except DeviceError:
            return None, "cannot_connect"
        self._client = client
        return info, None

    async def async_step_user(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Ask for the device address."""
        errors: dict[str, str] = {}
        if user_input is not None:
            host = user_input[CONF_HOST].strip()
            port = int(user_input.get(CONF_PORT, DEFAULT_PORT))
            user = user_input.get(CONF_USERNAME) or None
            pw = user_input.get(CONF_PASSWORD) or None
            info, err = await self._connect(host, port, user, pw)
            if info is None:
                errors["base"] = err or "cannot_connect"
            else:
                await self.async_set_unique_id(info["device_id"])
                self._abort_if_unique_id_configured(updates={CONF_HOST: host, CONF_PORT: port})
                self._host, self._port, self._username, self._password = host, port, user, pw
                self._device_info = info
                return await self.async_step_vin()
        return self.async_show_form(
            step_id="user",
            data_schema=vol.Schema(
                {
                    vol.Required(CONF_HOST, default=(user_input or {}).get(CONF_HOST, "")): _text(),
                    vol.Optional(CONF_PORT, default=(user_input or {}).get(CONF_PORT, DEFAULT_PORT)): NumberSelector(
                        NumberSelectorConfig(min=1, max=65535, step=1, mode=NumberSelectorMode.BOX)
                    ),
                    vol.Optional(CONF_USERNAME): _text(),
                    vol.Optional(CONF_PASSWORD): _text(type=TextSelectorType.PASSWORD),
                }
            ),
            errors=errors,
        )

    async def async_step_zeroconf(self, discovery_info: ZeroconfServiceInfo) -> ConfigFlowResult:
        """Handle mDNS discovery (``_obd2._tcp``)."""
        host = str(discovery_info.host)
        port = discovery_info.port or DEFAULT_PORT
        info, err = await self._connect(host, port, None, None)
        if info is None and err != "invalid_auth":
            return self.async_abort(reason="cannot_connect" if err == "cannot_connect" else err or "cannot_connect")
        if info is not None:
            await self.async_set_unique_id(info["device_id"])
            self._abort_if_unique_id_configured(updates={CONF_HOST: host, CONF_PORT: port})
            self._device_info = info
            self.context["title_placeholders"] = {"name": info["device_id"]}
        else:  # credentials needed before we can even identify the device
            name = discovery_info.name.split(".")[0]
            await self.async_set_unique_id(name)
            self._abort_if_unique_id_configured(updates={CONF_HOST: host, CONF_PORT: port})
            self.context["title_placeholders"] = {"name": name}
        self._host, self._port = host, port
        return await self.async_step_zeroconf_confirm()

    async def async_step_zeroconf_confirm(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Confirm a discovered device (asks for credentials when it requires them)."""
        if user_input is not None:
            if getattr(self, "_device_info", None) is None or user_input.get(CONF_USERNAME):
                self._username = user_input.get(CONF_USERNAME) or None
                self._password = user_input.get(CONF_PASSWORD) or None
                info, err = await self._connect(self._host, self._port, self._username, self._password)
                if info is None:
                    return self._zc_form({"base": err or "cannot_connect"})
                self._device_info = info
                await self.async_set_unique_id(info["device_id"], raise_on_progress=False)
                self._abort_if_unique_id_configured(updates={CONF_HOST: self._host, CONF_PORT: self._port})
            return await self.async_step_vin()
        return self._zc_form({})

    def _zc_form(self, errors: dict[str, str]) -> ConfigFlowResult:
        needs_auth = getattr(self, "_device_info", None) is None
        schema = vol.Schema(
            {vol.Required(CONF_USERNAME): _text(), vol.Required(CONF_PASSWORD): _text(type=TextSelectorType.PASSWORD)}
            if needs_auth
            else {}
        )
        return self.async_show_form(
            step_id="zeroconf_confirm",
            data_schema=schema,
            errors=errors,
            description_placeholders={"host": self._host},
        )

    # ---- re-authentication
    async def async_step_reauth(self, entry_data: dict[str, Any]) -> ConfigFlowResult:
        """Credentials were rejected."""
        self._reauth_entry = self._get_reauth_entry()
        return await self.async_step_reauth_confirm()

    async def async_step_reauth_confirm(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Ask for new credentials."""
        assert self._reauth_entry is not None
        errors: dict[str, str] = {}
        if user_input is not None:
            data = self._reauth_entry.data
            info, err = await self._connect(
                data[CONF_HOST], data.get(CONF_PORT, DEFAULT_PORT), user_input[CONF_USERNAME], user_input[CONF_PASSWORD]
            )
            if info is None:
                errors["base"] = err or "cannot_connect"
            else:
                return self.async_update_reload_and_abort(
                    self._reauth_entry,
                    data_updates={CONF_USERNAME: user_input[CONF_USERNAME], CONF_PASSWORD: user_input[CONF_PASSWORD]},
                )
        return self.async_show_form(
            step_id="reauth_confirm",
            data_schema=vol.Schema(
                {
                    vol.Required(CONF_USERNAME): _text(),
                    vol.Required(CONF_PASSWORD): _text(type=TextSelectorType.PASSWORD),
                }
            ),
            errors=errors,
        )

    # ---- finish
    async def _finish(self, ack: dict[str, Any]) -> ConfigFlowResult:
        assert self._confirmed is not None
        data = {
            CONF_HOST: self._host,
            CONF_PORT: self._port,
            CONF_DEVICE_ID: self._device_info["device_id"],
            CONF_VIN: self._confirmed.vin,
        }
        if self._username:
            data[CONF_USERNAME] = self._username
            data[CONF_PASSWORD] = self._password or ""
        return self.async_create_entry(
            title=self._confirmed.title or self._device_info["device_id"], data=data, options=self._entry_options()
        )

    @staticmethod
    @callback
    def async_get_options_flow(config_entry: ConfigEntry) -> OptionsFlow:
        """Options flow."""
        return ObdOptionsFlow()


class ObdOptionsFlow(_VehicleSetupMixin, OptionsFlow):
    """Re-send the configuration, change the vehicle/PID selection, refresh the OBDb cache."""

    def __init__(self) -> None:
        self._groups = []
        self._pids = []
        self._vin_warnings = []

    async def _ensure_client(self) -> None:
        from . import client_from_entry

        self._client = client_from_entry(self.hass, self.config_entry)

    async def async_step_init(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Menu."""
        return self.async_show_menu(step_id="init", menu_options=["resend", "change_vehicle", "refresh_database"])

    async def async_step_resend(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Re-deliver the stored vehicle and selection; the device keeps its own PID selection."""
        await self._ensure_client()
        opts = self.config_entry.options
        errors: dict[str, str] = {}
        if user_input is not None:
            try:
                confirmed = ConfirmedVehicle.from_dict(opts[CONF_CONFIRMED_VEHICLE])
                source = opts[CONF_PID_SOURCE]
                ss = await self._obdb_client().get_signalset(source["repo"], confirmed.year)
                tr = translate(ss, confirmed.year)
                pids = select_groups(tr, set(opts[CONF_SELECTED_GROUPS]))
                config = build_device_config(confirmed, f"obdb:{source['repo']}", source["quality"], pids)
                await self._client.push_config(config, apply_defaults=bool(user_input.get("reset_selection")))
            except (DeviceError, ObdbError, KeyError) as err:
                errors["base"] = "delivery_failed"
                return self.async_show_form(
                    step_id="resend",
                    data_schema=self._resend_schema(),
                    errors=errors,
                    description_placeholders={"error": str(err)},
                )
            return self.async_create_entry(data=dict(opts))
        return self.async_show_form(
            step_id="resend", data_schema=self._resend_schema(), description_placeholders={"error": ""}
        )

    @staticmethod
    def _resend_schema() -> vol.Schema:
        return vol.Schema({vol.Optional("reset_selection", default=False): BooleanSelector()})

    async def async_step_change_vehicle(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Run the vehicle -> source -> signals -> deliver sequence again."""
        await self._ensure_client()
        self._vin = str(self.config_entry.data.get(CONF_VIN, ""))
        self._apply_defaults_next = True  # new vehicle: take the new defaults
        return await self.async_step_vin()

    async def async_step_refresh_database(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        """Drop the cached OBDb data so the next lookup fetches fresh files."""
        if user_input is not None:
            await self._obdb_client().clear_cache()
            return self.async_create_entry(data=dict(self.config_entry.options))
        return self.async_show_form(step_id="refresh_database", data_schema=vol.Schema({}))

    async def _finish(self, ack: dict[str, Any]) -> ConfigFlowResult:
        return self.async_create_entry(data=self._entry_options())
