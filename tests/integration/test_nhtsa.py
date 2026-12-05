"""NHTSA vPIC response parsing and client behaviour (mocked HTTP)."""

import aiohttp
import pytest
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from custom_components.obd2_vehicle.nhtsa import NhtsaClient, NhtsaError, parse_decode_response
from custom_components.obd2_vehicle.vehicle import Powertrain, classify_powertrain

from .conftest import load_json

VIN = "1HGCM82633A004352"


def test_parse_real_response():
    d = parse_decode_response(VIN, load_json("nhtsa_honda_accord_live.json"))
    assert (d.make, d.model, d.model_year, d.trim) == ("HONDA", "Accord", 2003, "EX-V6")
    assert d.decode_ok and d.has_identity
    assert d.raw["Make"] == "HONDA"  # raw record preserved


def test_parse_incomplete_multi_error_response():
    d = parse_decode_response(VIN, load_json("nhtsa_partial.json"))
    assert d.error_codes == ["1", "6", "8"]
    assert not d.decode_ok
    assert d.make == "FORD" and d.model == "" and not d.has_identity
    assert d.model_year == 2021


@pytest.mark.parametrize("payload", [{}, {"Results": []}, {"Results": ["x"]}, {"Results": None}])
def test_parse_rejects_unusable_payloads(payload):
    with pytest.raises(NhtsaError):
        parse_decode_response(VIN, payload)


def test_non_numeric_year_is_unknown():
    p = load_json("nhtsa_honda_accord_live.json")
    p["Results"][0]["ModelYear"] = ""
    assert parse_decode_response(VIN, p).model_year is None


async def test_client_decodes(hass, aioclient_mock):
    aioclient_mock.get(
        f"https://vpic.nhtsa.dot.gov/api/vehicles/DecodeVinValues/{VIN}",
        json=load_json("nhtsa_honda_accord_live.json"),
    )
    d = await NhtsaClient(async_get_clientsession(hass)).decode(VIN)
    assert d.model == "Accord"
    assert aioclient_mock.mock_calls[0][1].query["format"] == "json"


@pytest.mark.parametrize(
    "kw", [{"status": 500}, {"exc": aiohttp.ClientConnectionError("down")}, {"exc": TimeoutError()}]
)
async def test_client_maps_failures(hass, aioclient_mock, kw):
    aioclient_mock.get(f"https://vpic.nhtsa.dot.gov/api/vehicles/DecodeVinValues/{VIN}", **kw)
    with pytest.raises(NhtsaError):
        await NhtsaClient(async_get_clientsession(hass)).decode(VIN)


def _dec(**kw):
    p = load_json("nhtsa_honda_accord_live.json")
    p["Results"][0].update(kw)
    return parse_decode_response(VIN, p)


def test_powertrain_classification():
    assert classify_powertrain(parse_decode_response(VIN, load_json("nhtsa_rav4_hybrid.json")))[0] is Powertrain.HEV
    assert (
        classify_powertrain(_dec(ElectrificationLevel="Plug-in Hybrid Electric Vehicle (PHEV)"))[0] is Powertrain.PHEV
    )
    assert (
        classify_powertrain(_dec(ElectrificationLevel="Battery Electric Vehicle (BEV)", FuelTypePrimary="Electric"))[0]
        is Powertrain.BEV
    )
    assert classify_powertrain(_dec(ElectrificationLevel="Mild Hybrid Electric Vehicle (MHEV)"))[0] is Powertrain.MHEV
    assert classify_powertrain(_dec(FuelTypePrimary="Electric", FuelTypeSecondary=""))[0] is Powertrain.BEV
    pt, notes = classify_powertrain(_dec())  # Gasoline, no electrification data: assumption is flagged
    assert pt is Powertrain.ICE and notes
    assert classify_powertrain(_dec(FuelTypePrimary="", FuelTypeSecondary=""))[0] is Powertrain.UNKNOWN
    pt, notes = classify_powertrain(_dec(Model="RAV4 Hybrid"))
    assert pt is Powertrain.HEV and notes
    assert classify_powertrain(_dec(Model="RAV4 Prime"))[0] is Powertrain.PHEV
