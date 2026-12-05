"""Dynamic entity creation, unique-id stability, availability and diagnostics (real firmware model behind HA)."""

import pytest
from homeassistant.config_entries import ConfigEntryState
from homeassistant.helpers import entity_registry as er
from pytest_homeassistant_custom_component.common import MockConfigEntry

from custom_components.obd2_vehicle.const import (
    CONF_CONFIRMED_VEHICLE,
    CONF_DECODED_VEHICLE,
    CONF_DEVICE_ID,
    CONF_HOST,
    CONF_PID_SOURCE,
    CONF_SELECTED_GROUPS,
    CONF_VIN,
    DOMAIN,
)
from custom_components.obd2_vehicle.diagnostics import async_get_config_entry_diagnostics
from custom_components.obd2_vehicle.pid_database import parse_signalset
from custom_components.obd2_vehicle.pid_translate import build_device_config, translate
from custom_components.obd2_vehicle.vehicle import ConfirmedVehicle, Powertrain

from .conftest import load_fixture
from .ha_bridge import HOST, SimBridge
from .sim_server import SimDevice

pytestmark = pytest.mark.usefixtures("auto_enable_custom_integrations")
VEH = ConfirmedVehicle("1HGCM82633A004352", "Honda", "Accord", 2003, Powertrain.ICE)
DEV = "obd2-sim"


@pytest.fixture
async def bridge(device_sim_binary, aioclient_mock):
    sim = SimDevice(device_sim_binary)
    await sim.start(http=False)
    b = SimBridge(sim)
    b.install(aioclient_mock)
    yield b
    await sim.stop()


def sae_cfg(enabled=("RPM", "ECT"), drop=()):
    pids = translate(parse_signalset("SAEJ1979", "default.json", load_fixture("obdb_saej1979_excerpt.json")), None).pids
    pids = [p for p in pids if p["id"] not in drop]
    for p in pids:
        p["enabled"] = p["id"] in enabled
    return build_device_config(VEH, "obdb:SAEJ1979", "generic", pids)


async def push(bridge, cfg, query="-"):
    status, body = await bridge.sim._roundtrip(
        f"POST /api/v1/config {query} {len(__import__('json').dumps(cfg, separators=(',', ':')).encode())}".encode(),
        __import__("json").dumps(cfg, separators=(",", ":")).encode(),
    )
    assert status == 200, body
    return body


def make_entry():
    return MockConfigEntry(
        domain=DOMAIN,
        title="2003 Honda Accord",
        unique_id=DEV,
        data={CONF_HOST: HOST, CONF_DEVICE_ID: DEV, CONF_VIN: VEH.vin},
        options={
            CONF_CONFIRMED_VEHICLE: VEH.to_dict(),
            CONF_DECODED_VEHICLE: {"vin": VEH.vin, "make": "HONDA"},
            CONF_PID_SOURCE: {"repo": "SAEJ1979", "quality": "generic", "year": 2003},
            CONF_SELECTED_GROUPS: sorted(
                translate(
                    parse_signalset("SAEJ1979", "default.json", load_fixture("obdb_saej1979_excerpt.json")), None
                ).groups
            ),
        },
    )


async def setup(hass, bridge, cfg=None):
    await push(bridge, cfg or sae_cfg())
    await bridge.sim.poll(8000)
    entry = make_entry()
    entry.add_to_hass(hass)
    assert await hass.config_entries.async_setup(entry.entry_id)
    await hass.async_block_till_done()
    return entry


def pid_entities(hass, entry):
    reg = er.async_get(hass)
    return {
        e.unique_id[len(f"{DEV}_pid_") :]: e
        for e in er.async_entries_for_config_entry(reg, entry.entry_id)
        if e.unique_id.startswith(f"{DEV}_pid_")
    }


async def sim_post(bridge, path, doc):
    import json

    body = json.dumps(doc, separators=(",", ":")).encode()
    status, payload = await bridge.sim._roundtrip(f"POST {path} - {len(body)}".encode(), body)
    assert status == 200, payload
    return payload


async def refresh(hass, entry, bridge, poll=0):
    if poll:
        await bridge.sim.poll(poll)
    await entry.runtime_data.coordinator.async_refresh()
    await hass.async_block_till_done()


async def test_only_selected_pids_become_entities(hass, bridge):
    entry = await setup(hass, bridge)
    ents = pid_entities(hass, entry)
    assert set(ents) == {"RPM", "ECT"}  # not the other ~dozen available PIDs
    rpm = hass.states.get(ents["RPM"].entity_id)
    assert float(rpm.state) == 1726.0
    assert rpm.attributes["unit_of_measurement"] == "rpm" and rpm.attributes["state_class"] == "measurement"
    ect = hass.states.get(ents["ECT"].entity_id)
    assert (
        float(ect.state) == 83.0
        and ect.attributes["device_class"] == "temperature"
        and ect.attributes["unit_of_measurement"] == "°C"
    )
    assert "request" in rpm.attributes and rpm.attributes["group"]


async def test_diagnostic_entities(hass, bridge):
    entry = await setup(hass, bridge)
    reg = er.async_get(hass)
    ids = {e.unique_id: e for e in er.async_entries_for_config_entry(reg, entry.entry_id)}
    for key in (
        "vin",
        "firmware",
        "configured_pids",
        "active_pids",
        "mqtt_last_publish",
        "device_online",
        "obd_connected",
        "mqtt_connected",
    ):
        assert f"{DEV}_{key}" in ids, key
    assert hass.states.get(ids[f"{DEV}_active_pids"].entity_id).state == "2"
    assert hass.states.get(ids[f"{DEV}_firmware"].entity_id).state == "1.0.0-sim"
    assert hass.states.get(ids[f"{DEV}_obd_connected"].entity_id).state == "on"
    assert hass.states.get(ids[f"{DEV}_mqtt_connected"].entity_id).state == "off"
    assert hass.states.get(ids[f"{DEV}_device_online"].entity_id).state == "on"
    assert hass.states.get(ids[f"{DEV}_mqtt_last_publish"].entity_id).state == "unknown"  # never published
    assert ids[f"{DEV}_vin"].entity_category.value == "diagnostic"


async def test_unique_ids_are_stable_across_reload_and_repush(hass, bridge):
    entry = await setup(hass, bridge)
    before = {k: e.entity_id for k, e in pid_entities(hass, entry).items()}
    assert await hass.config_entries.async_reload(entry.entry_id)
    await hass.async_block_till_done()
    assert {k: e.entity_id for k, e in pid_entities(hass, entry).items()} == before
    await push(bridge, sae_cfg())  # identical configuration delivered again
    await refresh(hass, entry, bridge, 2000)
    assert {k: e.entity_id for k, e in pid_entities(hass, entry).items()} == before
    await push(bridge, sae_cfg(enabled=("RPM", "ECT", "LOAD_PCT")), query="apply_defaults=1")
    await refresh(hass, entry, bridge)
    after = {k: e.entity_id for k, e in pid_entities(hass, entry).items()}
    assert set(after) >= set(before) and all(after[k] == v for k, v in before.items())


async def test_device_side_selection_drives_entities(hass, bridge):
    entry = await setup(hass, bridge)
    ents = pid_entities(hass, entry)
    # the user enables another PID on the device's own web page -> HA grows an entity for it
    await sim_post(bridge, "/api/v1/pids/LOAD_PCT", {"enabled": True})
    await refresh(hass, entry, bridge, 4000)
    assert "LOAD_PCT" in pid_entities(hass, entry)
    # ...and disabling one makes its entity unavailable instead of deleting/renaming it
    await sim_post(bridge, "/api/v1/pids/RPM", {"enabled": False})
    await refresh(hass, entry, bridge)
    assert hass.states.get(ents["RPM"].entity_id).state == "unavailable"
    await sim_post(bridge, "/api/v1/pids/RPM", {"enabled": True})
    await refresh(hass, entry, bridge, 4000)
    assert hass.states.get(ents["RPM"].entity_id).state != "unavailable"


async def test_pids_removed_from_configuration_leave_the_registry(hass, bridge):
    entry = await setup(hass, bridge)
    assert "ECT" in pid_entities(hass, entry)
    await push(bridge, sae_cfg(enabled=("RPM",), drop=("ECT",)))
    await refresh(hass, entry, bridge)
    assert "ECT" not in pid_entities(hass, entry)
    assert "RPM" in pid_entities(hass, entry)


async def test_unreachable_device_marks_pid_entities_unavailable_but_reports_offline(hass, bridge):
    entry = await setup(hass, bridge)
    ents = pid_entities(hass, entry)
    bridge.unreachable = True
    await entry.runtime_data.coordinator.async_refresh()
    await hass.async_block_till_done()
    assert hass.states.get(ents["RPM"].entity_id).state == "unavailable"
    reg = er.async_get(hass)
    online = reg.async_get_entity_id("binary_sensor", DOMAIN, f"{DEV}_device_online")
    assert hass.states.get(online).state == "off"
    bridge.unreachable = False
    await refresh(hass, entry, bridge)
    assert hass.states.get(ents["RPM"].entity_id).state != "unavailable"


async def test_setup_retries_when_device_is_offline(hass, bridge):
    bridge.unreachable = True
    entry = make_entry()
    entry.add_to_hass(hass)
    assert not await hass.config_entries.async_setup(entry.entry_id)
    assert entry.state is ConfigEntryState.SETUP_RETRY


async def test_enumeration_pids_become_enum_sensors(hass, bridge):
    cfg = sae_cfg()
    cfg["pids"].append(
        {
            "id": "GEAR",
            "name": "Gear",
            "group": "X",
            "tx": "7E0",
            "rx": "7E8",
            "ext": None,
            "service": "01",
            "pid": "0C",
            "bit_start": 0,
            "bit_len": 8,
            "mul": 1,
            "div": 1,
            "add": 0,
            "signed": False,
            "le": False,
            "null_min": None,
            "null_max": None,
            "unit": "",
            "device_class": None,
            "state_class": None,
            "interval_s": 5,
            "enabled": True,
            "map": {"26": "Neutral", "27": "Drive"},
        }
    )
    entry = await setup(hass, bridge, cfg)
    ent = pid_entities(hass, entry)["GEAR"]
    st = hass.states.get(ent.entity_id)
    assert st.attributes["device_class"] == "enum" and st.attributes["options"] == ["Neutral", "Drive"]
    assert st.state == "Neutral"  # raw 0x1A = 26


async def test_diagnostics_redact_vin_and_host(hass, bridge):
    entry = await setup(hass, bridge)
    diag = await async_get_config_entry_diagnostics(hass, entry)
    text = str(diag)
    assert VEH.vin not in text and HOST not in text
    assert diag["device"]["pids"]["count"] >= 2 and set(diag["device"]["pids"]["enabled"]) == {"RPM", "ECT"}
    assert diag["entry"]["options"][CONF_CONFIRMED_VEHICLE]["make"] == "Honda"


async def test_options_flow_resend_preserves_device_selection(hass, aioclient_mock, bridge):
    from .ha_bridge import mock_internet

    mock_internet(aioclient_mock, repo="SAEJ1979", signalset="obdb_saej1979_excerpt.json", repos=["SAEJ1979"])
    entry = await setup(hass, bridge)
    await sim_post(bridge, "/api/v1/pids/LOAD_PCT", {"enabled": True})  # chosen on the device
    res = await hass.config_entries.options.async_init(entry.entry_id)
    assert res["type"].value == "menu"
    res = await hass.config_entries.options.async_configure(res["flow_id"], {"next_step_id": "resend"})
    assert res["step_id"] == "resend"
    res = await hass.config_entries.options.async_configure(res["flow_id"], {"reset_selection": False})
    assert res["type"].value == "create_entry"
    await hass.async_block_till_done()
    _, body = await bridge.sim._roundtrip(b"GET /api/v1/pids - 0")
    import json as _j

    enabled = {p["id"] for p in _j.loads(body)["pids"] if p["enabled"]}
    assert "LOAD_PCT" in enabled  # the device's choice survived HA's re-send
