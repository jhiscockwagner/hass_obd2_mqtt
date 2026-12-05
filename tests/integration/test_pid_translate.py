"""OBDb -> device configuration translation."""

import json
import zlib

import pytest
from homeassistant.components.sensor import DEVICE_CLASS_UNITS, SensorDeviceClass

from custom_components.obd2_vehicle.const import MAX_DEVICE_PIDS, MIN_INTERVAL_S
from custom_components.obd2_vehicle.pid_database import parse_signalset
from custom_components.obd2_vehicle.pid_translate import (
    _UNITS,
    ALLOWED_SERVICES,
    body_crc32,
    build_device_config,
    default_groups,
    derive_response_id,
    select_groups,
    serialize,
    translate,
)
from custom_components.obd2_vehicle.vehicle import ConfirmedVehicle, Powertrain

from .conftest import load_fixture


def ss_from(commands):
    return parse_signalset("T", "default.json", json.dumps({"commands": commands}))


def cmd(service="01", pid="0C", hdr="7E0", rax="7E8", freq=1, signals=None, **kw):
    return {
        "hdr": hdr,
        "rax": rax,
        "cmd": {service: pid},
        "freq": freq,
        "signals": signals or [{"id": "S1", "path": "G", "name": "S1", "fmt": {"len": 8}}],
        **kw,
    }


def one(fmt, **kw):
    sig = {"id": "S1", "path": "G", "name": "Sig", "fmt": fmt, **kw}
    r = translate(ss_from([cmd(signals=[sig])]), None)
    return (r.pids[0] if r.pids else None), r


def test_scaling_fields_pass_through():
    p, _ = one(
        {"bix": 8, "len": 16, "mul": 12.207, "div": 10000, "add": -1.5, "sign": True, "unit": "volts", "nullmin": 0}
    )
    assert (p["bit_start"], p["bit_len"], p["mul"], p["div"], p["add"], p["signed"]) == (
        8,
        16,
        12.207,
        10000,
        -1.5,
        True,
    )
    assert p["null_min"] == 0 and p["null_max"] is None
    assert (p["unit"], p["device_class"], p["state_class"]) == ("V", "voltage", "measurement")
    assert p["tx"] == "7E0" and p["rx"] == "7E8" and p["service"] == "01" and p["pid"] == "0C" and p["ext"] is None


def test_defaults_when_fields_absent():
    p, _ = one({"len": 8})
    assert (p["bit_start"], p["mul"], p["div"], p["add"], p["signed"], p["le"]) == (0, 1.0, 1.0, 0.0, False, False)


def test_extended_address_and_29bit_ids():
    p = translate(ss_from([cmd(service="22", pid="1004", hdr="750", rax="758", eax="2a")]), None).pids[0]
    assert p["ext"] == "2A"
    p = translate(ss_from([cmd(hdr="18DA10F1", rax=None)]), None).pids[0]
    assert (p["tx"], p["rx"]) == ("18DA10F1", "18DAF110")


def test_response_id_derivation():
    assert derive_response_id("7E0", None) == "7E8" and derive_response_id("7E3", None) == "7EB"
    assert derive_response_id("7E0", "7E9") == "7E9"
    assert derive_response_id("18DA10F1", None) == "18DAF110"
    assert derive_response_id("700", None) == "708"
    assert derive_response_id("XYZ", None) is None


def test_underivable_response_id_is_dropped_not_guessed():
    r = translate(ss_from([cmd(hdr="123", rax=None)]), None)
    assert not r.pids and "not derivable" in r.dropped[0].reason


@pytest.mark.parametrize("svc", ["04", "10", "11", "14", "19", "27", "2E", "2F", "31", "34", "3E", "85", "0A", "03"])
def test_forbidden_services_never_reach_the_device(svc):
    r = translate(ss_from([cmd(service=svc, pid="0C")]), None)
    assert not r.pids
    assert "not permitted" in r.dropped[0].reason


def test_only_whitelisted_services_translate():
    for svc in sorted(ALLOWED_SERVICES):
        pid = {"01": "0C", "09": "02", "02": "0C00", "22": "F190", "21": "01"}[svc]
        assert len(translate(ss_from([cmd(service=svc, pid=pid)]), None).pids) == 1, svc


def test_pid_length_and_format_checks():
    assert not translate(ss_from([cmd(service="01", pid="0C0D")]), None).pids
    assert not translate(ss_from([cmd(service="22", pid="F1")]), None).pids
    assert not translate(ss_from([cmd(service="01", pid="ZZ")]), None).pids
    assert not translate(ss_from([cmd(service="01", pid="0")]), None).pids


def test_unsupported_formats_are_dropped_with_reason():
    for fmt, why in [
        ({"len": 40}, "length"),
        ({"len": 0}, "length"),
        ({"len": 8, "div": 0}, "division"),
        ({"bix": 4, "len": 8, "blsb": True}, "aligned"),
        ({"len": 8, "map": {"x": {"value": "A"}}}, "map key"),
    ]:
        p, r = one(fmt)
        assert p is None and why in r.dropped[0].reason, fmt


def test_blsb_aligned_becomes_little_endian():
    ss = parse_signalset("Hyundai-IONIQ-5", "default.json", load_fixture("obdb_ioniq5_blsb_excerpt.json"))
    r = translate(ss, None)
    assert r.pids and all(p["le"] for p in r.pids if p["bit_len"] == 16)


def test_enumerations_become_text_sensors_without_unit():
    sig = {
        "id": "ODO_UNIT",
        "path": "Trips",
        "name": "Unit",
        "fmt": {
            "len": 8,
            "map": {"1": {"description": "Kilometers", "value": "KM"}, "2": {"description": "Miles", "value": "MI"}},
        },
    }
    p = translate(ss_from([cmd(signals=[sig])]), None).pids[0]
    assert p["map"] == {"1": "Kilometers", "2": "Miles"}
    assert p["unit"] == "" and p["device_class"] is None and p["state_class"] is None


def test_binary_units_carry_their_semantics():
    for unit, expected in [
        ("offon", {"0": "Off", "1": "On"}),
        ("noyes", {"0": "No", "1": "Yes"}),
        ("yesno", {"0": "Yes", "1": "No"}),
    ]:
        p, _ = one({"len": 1, "unit": unit})
        assert p["map"] == expected


def test_signal_id_and_duplicates():
    sigs = [
        {"id": "A", "path": "G", "name": "a", "fmt": {"len": 8}},
        {"id": "A", "path": "G", "name": "dup", "fmt": {"len": 8}},
        {"id": "bad id!", "path": "G", "name": "b", "fmt": {"len": 8}},
    ]
    r = translate(ss_from([cmd(signals=sigs)]), None)
    assert [p["id"] for p in r.pids] == ["A"]
    assert {d.reason for d in r.dropped} == {"duplicate signal id", "signal id contains unsupported characters"}


def test_interval_is_clamped_to_safe_range():
    assert (
        one(
            {"len": 8},
        )[0]["interval_s"]
        == 1.0
    )
    r = translate(ss_from([cmd(freq=0.05)]), None)
    assert r.pids[0]["interval_s"] == MIN_INTERVAL_S
    r = translate(ss_from([cmd(freq=10**9)]), None)
    assert r.pids[0]["interval_s"] == 86400.0


def test_hidden_signals_and_default_enabled():
    sigs = [
        {"id": "A", "path": "G", "name": "a", "fmt": {"len": 8}, "suggestedMetric": "speed"},
        {"id": "B", "path": "G", "name": "b", "fmt": {"len": 8}, "hidden": True},
        {"id": "C", "path": "G", "name": "c", "fmt": {"len": 8}},
    ]
    r = translate(ss_from([cmd(signals=sigs)]), None)
    assert {p["id"]: p["enabled"] for p in r.pids} == {"A": True, "C": False}
    assert [p["id"] for p in translate(ss_from([cmd(signals=sigs)]), None, include_hidden=True).pids] == ["A", "B", "C"]


def test_year_filtering_applies_before_translation():
    ss = ss_from(
        [
            cmd(signals=[{"id": "OLD", "path": "G", "name": "o", "fmt": {"len": 8}}], filter={"to": 2018}),
            cmd(pid="0D", signals=[{"id": "NEW", "path": "G", "name": "n", "fmt": {"len": 8}}], filter={"from": 2019}),
        ]
    )
    assert [p["id"] for p in translate(ss, 2015).pids] == ["OLD"]
    assert [p["id"] for p in translate(ss, 2022).pids] == ["NEW"]
    assert len(translate(ss, None).pids) == 2


def test_synthetics_are_reported_not_translated():
    ss = parse_signalset("Toyota-RAV4", "default.json", load_fixture("obdb_toyota_rav4_excerpt.json"))
    r = translate(ss, 2020)
    assert any(d.id == "(synthetics)" for d in r.dropped)
    assert r.notices and "OBDb" in r.notices[0]


def test_real_toyota_fixture_translates_and_groups():
    ss = parse_signalset("Toyota-RAV4", "default.json", load_fixture("obdb_toyota_rav4_excerpt.json"))
    r = translate(ss, 2020)
    assert r.pids and r.groups
    assert sum(r.groups.values()) == len(r.pids)
    assert any(p["ext"] for p in r.pids)  # TPMS ECU uses extended addressing
    chosen = select_groups(r, set(list(r.groups)[:1]))
    assert chosen and all(p["group"] == next(iter(r.groups)) for p in chosen)


def test_default_groups_respect_capacity():
    sigs = [
        {"id": f"S{i}", "path": f"G{i % 3}", "name": "n", "fmt": {"len": 8}, "suggestedMetric": "x"}
        for i in range(MAX_DEVICE_PIDS * 2)
    ]
    cmds = [cmd(pid=f"{i // 3:02X}", signals=[s]) for i, s in enumerate(sigs[:90])]
    r = translate(ss_from(cmds), None)
    assert sum(r.groups[g] for g in default_groups(r)) <= MAX_DEVICE_PIDS


def test_every_unit_mapping_is_valid_for_home_assistant():
    for name, info in _UNITS.items():
        if info.device_class is None:
            continue
        dc = SensorDeviceClass(info.device_class)
        allowed = DEVICE_CLASS_UNITS.get(dc)
        assert allowed is None or info.unit in {getattr(u, "value", u) for u in allowed}, f"{name}: {info}"


def test_config_serialization_and_ack_crc():
    ss = parse_signalset("SAEJ1979", "default.json", load_fixture("obdb_saej1979_excerpt.json"))
    pids = translate(ss, None).pids
    veh = ConfirmedVehicle("1HGCM82633A004352", "Honda", "Accord", 2003, Powertrain.ICE, "EX-V6")
    cfg = build_device_config(veh, "obdb:SAEJ1979", "generic", pids)
    body = serialize(cfg)
    assert json.loads(body)["schema_version"] == 1
    assert json.loads(body)["vehicle"]["year"] == 2003 and json.loads(body)["vehicle"]["match"] == "generic"
    assert body == serialize(json.loads(body))  # deterministic round trip
    assert body_crc32(body) == f"{zlib.crc32(body):08x}"
