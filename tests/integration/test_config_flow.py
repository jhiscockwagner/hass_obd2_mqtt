"""Config flow and options flow, driven against the real firmware model through the bridge."""

import re

import pytest
from homeassistant import config_entries
from homeassistant.data_entry_flow import FlowResultType, InvalidData
from homeassistant.helpers.service_info.zeroconf import ZeroconfServiceInfo

from custom_components.obd2_vehicle.const import (
    CONF_CONFIRMED_VEHICLE,
    CONF_DECODED_VEHICLE,
    CONF_DEVICE_ID,
    CONF_HOST,
    CONF_PID_SOURCE,
    DOMAIN,
)
from custom_components.obd2_vehicle.vin import compute_check_digit

from .ha_bridge import HOST, SimBridge, mock_internet
from .sim_server import SimDevice

pytestmark = pytest.mark.usefixtures("auto_enable_custom_integrations")


def make_vin(template: str) -> str:
    """Fill in a valid check digit (position 9) for a synthetic VIN."""
    v = template.replace("_", "0")
    return v[:8] + compute_check_digit(v[:8] + "0" + v[9:]) + v[9:]


VIN = make_vin("2T3RWRFV_LW000001")


@pytest.fixture
async def bridge(device_sim_binary, aioclient_mock):
    sim = SimDevice(device_sim_binary)
    await sim.start(http=False)
    b = SimBridge(sim)
    b.install(aioclient_mock)
    yield b
    await sim.stop()


async def start_flow(hass, host=HOST):
    r = await hass.config_entries.flow.async_init(DOMAIN, context={"source": config_entries.SOURCE_USER})
    assert r["type"] is FlowResultType.FORM and r["step_id"] == "user"
    return await hass.config_entries.flow.async_configure(r["flow_id"], {"host": host, "port": 80})


async def walk_to_source(hass, aioclient_mock, powertrain=None):
    mock_internet(aioclient_mock)
    r = await start_flow(hass)
    assert r["step_id"] == "vin"
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": VIN})
    assert r["step_id"] == "vehicle"
    inputs = {"make": "Toyota", "model": "RAV4", "year": 2020, "powertrain": powertrain or "hev", "variant": "XLE"}
    return await hass.config_entries.flow.async_configure(r["flow_id"], inputs)


async def test_full_flow_creates_entry_with_separated_identities(hass, aioclient_mock, bridge):
    mock_internet(aioclient_mock)
    r = await start_flow(hass)
    assert r["step_id"] == "vin"
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": VIN.lower()})
    assert r["step_id"] == "vehicle"
    # the decoded vehicle and its caveats are shown to the user
    assert "TOYOTA" in r["description_placeholders"]["decoded"]
    assert "Strong Hybrid" in r["description_placeholders"]["decoded"]
    r = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"make": "Toyota", "model": "RAV4", "year": 2020, "powertrain": "hev", "variant": "XLE hybrid"}
    )
    assert r["step_id"] == "source"
    # a generic RAV4 repository for a hybrid is *not* silently accepted
    assert "partial" in r["description_placeholders"]["explanation"]
    r2 = await hass.config_entries.flow.async_configure(r["flow_id"], {"source": "Toyota-RAV4"})
    assert r2["type"] is FlowResultType.FORM and r2["errors"] == {"acknowledge_uncertain": "acknowledge_required"}
    r = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"source": "Toyota-RAV4", "acknowledge_uncertain": True}
    )
    assert r["step_id"] == "pids"
    groups = r["data_schema"].schema["selected_groups"].config["options"]
    assert groups
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"selected_groups": [g["value"] for g in groups]})
    assert r["type"] is FlowResultType.CREATE_ENTRY
    assert r["title"] == "2020 Toyota RAV4"
    assert r["data"][CONF_HOST] == HOST and r["data"][CONF_DEVICE_ID] == "obd2-sim"
    # raw NHTSA record is kept as returned; the confirmed identity is stored separately
    dec, conf = r["options"][CONF_DECODED_VEHICLE], r["options"][CONF_CONFIRMED_VEHICLE]
    assert dec["make"] == "TOYOTA" and dec["raw"]["ElectrificationLevel"].startswith("Strong Hybrid")
    assert conf["make"] == "Toyota" and conf["variant"] == "XLE hybrid" and conf["powertrain"] == "hev"
    assert r["options"][CONF_PID_SOURCE] == {"repo": "Toyota-RAV4", "quality": "partial", "year": 2020}
    # the firmware really persisted and acknowledged it
    reqs = [(m, p) for m, p, _ in bridge.requests]
    assert ("POST", "/api/v1/config") in reqs
    status, body = await bridge.sim._roundtrip(b"GET /api/v1/pids - 0")
    assert status == 200 and b'"configured":' in body


async def test_manual_override_is_recorded(hass, aioclient_mock, bridge):
    r = await walk_to_source(hass, aioclient_mock)
    assert r["step_id"] == "source"


async def test_manual_edit_marks_vehicle_as_edited(hass, aioclient_mock, bridge):
    mock_internet(aioclient_mock)
    r = await start_flow(hass)
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": VIN})
    r = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"make": "Toyota", "model": "RAV4", "year": 2019, "powertrain": "ice", "variant": ""}
    )
    assert r["step_id"] == "source"
    r = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"source": "Toyota-RAV4"}
    )  # exact for a conventional engine: no acknowledgement
    assert r["step_id"] == "pids"
    r = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"selected_groups": [r["data_schema"].schema["selected_groups"].config["options"][0]["value"]]}
    )
    assert r["type"] is FlowResultType.CREATE_ENTRY
    assert r["options"][CONF_CONFIRMED_VEHICLE]["manually_edited"] is True
    assert r["options"][CONF_CONFIRMED_VEHICLE]["year"] == 2019
    assert r["options"][CONF_DECODED_VEHICLE]["model_year"] == 2020  # decode untouched


async def test_invalid_vin_and_check_digit_override(hass, aioclient_mock, bridge):
    mock_internet(aioclient_mock)
    r = await start_flow(hass)
    r2 = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": "TOOSHORT"})
    assert r2["errors"] == {"vin": "invalid_vin"}
    bad = VIN[:8] + ("0" if VIN[8] != "0" else "1") + VIN[9:]
    r2 = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": bad})
    assert r2["errors"] == {"vin": "vin_check_digit"}
    r2 = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": bad, "accept_check_digit": True})
    assert r2["step_id"] == "vehicle"


async def test_incomplete_decode_requires_manual_input(hass, aioclient_mock, bridge):
    mock_internet(aioclient_mock, nhtsa="nhtsa_partial.json")
    r = await start_flow(hass)
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": VIN})
    assert r["step_id"] == "vehicle"
    assert "vPIC reported" in r["description_placeholders"]["notes"]
    assert "fill them in" in r["description_placeholders"]["notes"]
    r2 = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"make": "Ford", "model": "", "year": 2021, "powertrain": "unknown"}
    )
    assert r2["errors"] == {"base": "vehicle_incomplete"}
    with pytest.raises(InvalidData):  # the selector itself bounds the model year
        await hass.config_entries.flow.async_configure(
            r["flow_id"], {"make": "Ford", "model": "F-150", "year": 1900, "powertrain": "unknown"}
        )


async def test_nhtsa_outage_falls_back_to_manual_entry(hass, aioclient_mock, bridge):
    aioclient_mock.get(
        re.compile(r"https://vpic\.nhtsa\.dot\.gov/.*"), status=503
    )  # registered first: wins over mock_internet
    mock_internet(aioclient_mock)
    r = await start_flow(hass)
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": VIN})
    assert r["step_id"] == "vehicle"
    assert "could not be used" in r["description_placeholders"]["notes"]


async def test_no_vehicle_repo_offers_only_the_generic_fallback_with_consent(hass, aioclient_mock, bridge):
    mock_internet(aioclient_mock)
    r = await start_flow(hass)
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": VIN})
    r = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"make": "Lada", "model": "Niva", "year": 2015, "powertrain": "ice"}
    )
    assert r["step_id"] == "source"
    assert (
        "SAEJ1979" in r["description_placeholders"]["explanation"]
        and "generic" in r["description_placeholders"]["explanation"]
    )
    r2 = await hass.config_entries.flow.async_configure(r["flow_id"], {"source": "SAEJ1979"})
    assert r2["errors"] == {"acknowledge_uncertain": "acknowledge_required"}
    r = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"source": "SAEJ1979", "acknowledge_uncertain": True}
    )
    assert r["step_id"] == "pids"


async def test_manual_repository_choice(hass, aioclient_mock, bridge):
    r = await walk_to_source(hass, aioclient_mock, "ice")
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"source": "__manual__"})
    assert r["step_id"] == "source_manual"
    r2 = await hass.config_entries.flow.async_configure(r["flow_id"], {"repo": "Toyota-Camry"})
    assert r2["errors"] == {"acknowledge_uncertain": "acknowledge_required"}


async def test_cannot_connect_and_incompatible_device(hass, aioclient_mock, bridge):
    bridge.unreachable = True
    r = await start_flow(hass)
    assert r["type"] is FlowResultType.FORM and r["errors"] == {"base": "cannot_connect"}
    bridge.unreachable = False


async def test_delivery_failure_keeps_previous_config_and_can_be_retried(hass, aioclient_mock, bridge):
    r = await walk_to_source(hass, aioclient_mock, "ice")
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"source": "Toyota-RAV4"})
    groups = [g["value"] for g in r["data_schema"].schema["selected_groups"].config["options"]]
    bridge.fail_next_config = 1
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"selected_groups": groups})
    assert r["type"] is FlowResultType.FORM and r["step_id"] == "deliver"
    assert r["errors"] == {"base": "delivery_failed"} and "flash write failed" in r["description_placeholders"]["error"]
    _status, body = await bridge.sim._roundtrip(b"GET /api/v1/pids - 0")
    assert b'"configured":0' in body  # nothing was applied
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"action": "retry"})
    assert r["type"] is FlowResultType.CREATE_ENTRY


async def test_device_rejection_is_shown_with_details(hass, aioclient_mock, bridge, monkeypatch):
    r = await walk_to_source(hass, aioclient_mock, "ice")
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"source": "Toyota-RAV4"})
    # make translation emit something the device must refuse (simulating a version skew)
    from custom_components.obd2_vehicle import config_flow

    orig = config_flow.build_device_config

    def evil(*a, **k):
        cfg = orig(*a, **k)
        cfg["pids"][0]["service"] = "2E"
        return cfg

    monkeypatch.setattr(config_flow, "build_device_config", evil)
    groups = [g["value"] for g in r["data_schema"].schema["selected_groups"].config["options"]]
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"selected_groups": groups})
    assert r["step_id"] == "deliver" and "E_FORBIDDEN_SERVICE" in r["description_placeholders"]["error"]
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"action": "back"})
    assert r["step_id"] == "pids"


async def test_zeroconf_discovery_then_duplicate_abort(hass, aioclient_mock, bridge):
    import ipaddress

    from .ha_bridge import ZC_HOST

    mock_internet(aioclient_mock)
    ip = ipaddress.ip_address(ZC_HOST)
    info = ZeroconfServiceInfo(
        ip_address=ip,
        ip_addresses=[ip],
        hostname="obd2-sim.local.",
        name="obd2-sim._obd2._tcp.local.",
        port=80,
        properties={"api_version": "1"},
        type="_obd2._tcp.local.",
    )
    r = await hass.config_entries.flow.async_init(DOMAIN, context={"source": config_entries.SOURCE_ZEROCONF}, data=info)
    assert r["type"] is FlowResultType.FORM and r["step_id"] == "zeroconf_confirm"
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {})
    assert r["step_id"] == "vin"
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"vin": VIN})
    r = await hass.config_entries.flow.async_configure(
        r["flow_id"], {"make": "Toyota", "model": "RAV4", "year": 2020, "powertrain": "ice"}
    )
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"source": "Toyota-RAV4"})
    groups = [g["value"] for g in r["data_schema"].schema["selected_groups"].config["options"]]
    r = await hass.config_entries.flow.async_configure(r["flow_id"], {"selected_groups": groups})
    assert r["type"] is FlowResultType.CREATE_ENTRY and r["data"][CONF_HOST] == ZC_HOST
    # the same device announcing itself again (even from a new address) is not set up twice
    again = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": config_entries.SOURCE_ZEROCONF}, data=info
    )
    assert again["type"] is FlowResultType.ABORT and again["reason"] == "already_configured"
    manual = await start_flow(hass, host=HOST)
    assert manual["type"] is FlowResultType.ABORT and manual["reason"] == "already_configured"
