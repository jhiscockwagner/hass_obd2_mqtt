"""End-to-end contract tests: the integration's DeviceClient against the real firmware model.

``tests/firmware/device_sim`` is built from the same headers that are compiled into the ESPHome
firmware (core_device_model.h).  A simulated ECU answers OBD requests, flash is a directory so a
REBOOT really reloads the persisted state.
"""

import json

import aiohttp
import pytest

from custom_components.obd2_vehicle.device_client import DeviceClient, DeviceRejected
from custom_components.obd2_vehicle.pid_database import parse_signalset
from custom_components.obd2_vehicle.pid_translate import build_device_config, translate
from custom_components.obd2_vehicle.vehicle import ConfirmedVehicle, Powertrain

from .conftest import load_fixture
from .sim_server import SimDevice

VEH = ConfirmedVehicle("1HGCM82633A004352", "Honda", "Accord", 2003, Powertrain.ICE)


@pytest.fixture
async def device(socket_enabled, device_sim_binary):
    sim = SimDevice(device_sim_binary)
    await sim.start()
    session = aiohttp.ClientSession()
    client = DeviceClient(session, "127.0.0.1", sim.port)
    yield sim, client
    await session.close()
    await sim.stop()


def sae_config(enabled=("RPM", "ECT")):
    ss = parse_signalset("SAEJ1979", "default.json", load_fixture("obdb_saej1979_excerpt.json"))
    pids = translate(ss, None).pids
    for p in pids:
        p["enabled"] = p["id"] in enabled
    return build_device_config(VEH, "obdb:SAEJ1979", "generic", pids), pids


async def test_info_matches_integration_expectations(device):
    _, client = device
    info = await client.get_info()
    assert info["api_version"] == 1 and info["schema_version"] == 1 and info["device_id"] == "obd2-sim"


async def test_delivery_is_acknowledged_persisted_and_survives_reboot(device):
    sim, client = device
    cfg, pids = sae_config()
    ack = await client.push_config(cfg, dry_run=True)
    assert ack["persisted"] is False and ack["pid_count"] == len(pids)
    ack = await client.push_config(cfg)
    assert ack["persisted"] is True and ack["pid_count"] == len(pids)
    await sim.command("REBOOT")
    listing = await client.get_pids()
    assert listing["configured"] == len(pids)
    assert {p["id"] for p in listing["pids"] if p["enabled"]} == {p["id"] for p in pids if p["enabled"]}
    cfg_back = (await client._request("GET", "/config"))["config"]
    assert cfg_back["vehicle"]["vin"] == VEH.vin and cfg_back["vehicle"]["match"] == "generic"


async def test_firmware_decodes_the_pids_the_integration_sent(device):
    sim, client = device
    cfg, _ = sae_config()
    await client.push_config(cfg)
    await sim.poll(8000)
    by_id = {p["id"]: p for p in (await client.get_pids())["pids"]}
    rpm = next(v for k, v in by_id.items() if v["pid"] == "0C" and v["enabled"])
    ect = next(v for k, v in by_id.items() if v["pid"] == "05" and v["enabled"])
    assert rpm["state"]["value"] == pytest.approx(1726.0)  # (0x1A*256+0xF8)/4
    assert ect["state"]["value"] == pytest.approx(83.0)  # 0x7B - 40
    veh = await client.get_vehicle()
    assert veh["obd_connected"] is True and veh["addressing"] == "11bit"
    status = await client.get_status()
    assert status["obd"]["connected"] is True and status["pids"]["enabled"] == 2


async def test_device_selection_survives_a_resend_and_reboot(device):
    sim, client = device
    cfg, pids = sae_config()
    await client.push_config(cfg)
    extra = next(p["id"] for p in pids if not p["enabled"])
    await client._request("POST", f"/pids/{extra}", body=b'{"enabled":true}')  # user enables a PID on the device
    first = next(p["id"] for p in pids if p["enabled"])
    await client._request("POST", f"/pids/{first}", body=b'{"enabled":false}')  # and disables another
    ack = await client.push_config(cfg)  # HA re-sends defaults
    assert ack["preserved_selection"] == len(pids)
    await sim.command("REBOOT")
    now = {p["id"]: p["enabled"] for p in (await client.get_pids())["pids"]}
    assert now[extra] is True and now[first] is False
    # explicit reset takes the sender's defaults back
    await client.push_config(cfg, apply_defaults=True)
    now = {p["id"]: p["enabled"] for p in (await client.get_pids())["pids"]}
    assert now[extra] is False and now[first] is True


async def test_forbidden_service_is_rejected_by_the_device_and_old_config_kept(device):
    sim, client = device
    cfg, _ = sae_config()
    await client.push_config(cfg)
    before = (await client.get_pids())["config_hash"]
    evil = json.loads(json.dumps(cfg))
    evil["pids"][0]["service"] = "04"  # clear DTCs: must never be accepted
    with pytest.raises(DeviceRejected) as e:
        await client.push_config(evil)
    assert e.value.code == "E_FORBIDDEN_SERVICE" and e.value.status == 422
    assert (await client.get_pids())["config_hash"] == before
    await sim.command("REBOOT")
    assert (await client.get_pids())["config_hash"] == before


async def test_storage_failure_keeps_previous_configuration(device):
    sim, client = device
    cfg, _ = sae_config()
    await client.push_config(cfg)
    before = (await client.get_pids())["config_hash"]
    changed = json.loads(json.dumps(cfg))
    changed["pids"][0]["mul"] = 3
    await sim.command("FAIL_WRITES 0")  # flash becomes read-only
    with pytest.raises(DeviceRejected) as e:
        await client.push_config(changed)
    assert e.value.code == "E_STORAGE"
    await sim.command("FAIL_WRITES -1")
    assert (await client.get_pids())["config_hash"] == before
    await sim.command("REBOOT")
    assert (await client.get_pids())["config_hash"] == before
    assert (await client.push_config(changed))["persisted"] is True  # retry succeeds


async def test_translated_real_obdb_data_is_accepted_by_the_firmware_validator(device):
    _sim, client = device
    for fixture, year in (
        ("obdb_toyota_rav4_excerpt.json", 2020),
        ("obdb_ioniq5_blsb_excerpt.json", 2023),
        ("obdb_saej1979_excerpt.json", None),
    ):
        ss = parse_signalset("X", "default.json", load_fixture(fixture))
        tr = translate(ss, year)
        assert tr.pids
        cfg = build_device_config(VEH, "obdb:X", "partial", tr.pids)
        ack = await client.push_config(cfg)
        assert ack["pid_count"] == len(tr.pids), fixture
