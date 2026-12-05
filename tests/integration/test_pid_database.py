"""OBDb parsing, year selection and the caching client."""

import json
from datetime import UTC, datetime, timedelta

import pytest
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from custom_components.obd2_vehicle.pid_database import (
    ObdbClient,
    ObdbError,
    ObdbRateLimited,
    choose_signalset_file,
    filter_allows,
    parse_generations,
    parse_signalset,
)

from .conftest import load_fixture

RAW = "https://raw.githubusercontent.com/OBDb"
API = "https://api.github.com"


def test_parse_real_signalset_structure():
    ss = parse_signalset("Toyota-RAV4", "default.json", load_fixture("obdb_toyota_rav4_excerpt.json"))
    assert ss.commands and not ss.warnings
    assert ss.synthetics == 1
    assert "OBDb" in ss.notice
    with_eax = [c for c in ss.commands if c.eax]
    assert with_eax and with_eax[0].hdr == "750" and with_eax[0].rax == "758"
    assert any(c.filter for c in ss.commands)
    sig = ss.commands[0].signals[0]
    assert sig.id and sig.fmt["len"]


def test_parse_saej1979_has_hidden_and_suggested_metric():
    ss = parse_signalset("SAEJ1979", "default.json", load_fixture("obdb_saej1979_excerpt.json"))
    sigs = [s for c in ss.commands for s in c.signals]
    assert any(s.suggested_metric for s in sigs)
    assert all(c.cmd.keys() == {"01"} for c in ss.commands)


def test_lenient_parse_and_skipped_commands():
    text = """{
      // a comment line some hand-edited files contain
      "commands": [
        {"hdr": "7E0", "rax": "7E8", "cmd": {"01": "0C"}, "freq": 1,
         "signals": [{"id": "RPM", "path": "Engine", "name": "RPM", "fmt": {"len": 16, "div": 4}},]},
        {"hdr": "7E0", "freq": 1, "signals": []},
        {"hdr": "7E0", "cmd": {}, "signals": []}
      ]
    }"""
    ss = parse_signalset("X", "default.json", text)
    assert len(ss.commands) == 1 and len(ss.warnings) == 2
    with pytest.raises(ObdbError):
        parse_signalset("X", "default.json", "not json at all")
    with pytest.raises(ObdbError):
        parse_signalset("X", "default.json", "[1,2]")


def test_filter_semantics():
    assert filter_allows({}, 2020)
    assert filter_allows({"from": 2013}, 2013) and not filter_allows({"from": 2013}, 2012)
    assert filter_allows({"to": 2018}, 2018) and not filter_allows({"to": 2018}, 2019)
    assert filter_allows({"from": 2016, "to": 2018}, 2017) and not filter_allows({"from": 2016, "to": 2018}, 2019)
    assert filter_allows({"years": [2020, 2022]}, 2022) and not filter_allows({"years": [2020, 2022]}, 2021)


def test_commands_for_year_applies_filters_and_hides_debug():
    ss = parse_signalset("Toyota-RAV4", "default.json", load_fixture("obdb_toyota_rav4_excerpt.json"))
    all_cmds = ss.commands_for_year(None)
    y2012 = ss.commands_for_year(2012)
    y2020 = ss.commands_for_year(2020)
    assert len(y2012) != len(y2020) or len(all_cmds) != len(y2020)
    for c in y2020:
        assert filter_allows(c.filter, 2020)
    ss.commands[0].debug = True
    assert ss.commands[0] not in ss.commands_for_year(None)
    assert ss.commands[0] in ss.commands_for_year(None, include_debug=True)


def test_choose_signalset_file():
    files = ["default.json", "2012-2020.json", "2021-2027.json"]
    assert choose_signalset_file(files, 2015) == "2012-2020.json"
    assert choose_signalset_file(files, 2021) == "2021-2027.json"
    assert choose_signalset_file(files, 2005) == "default.json"
    assert choose_signalset_file(files, None) == "default.json"
    assert choose_signalset_file(["default.json"], 2020) == "default.json"


def test_parse_generations():
    gens = parse_generations(
        "generations:\n  - name: A\n    start_year: 2013\n    end_year: 2018\n    description: x\n  - name: B\n    start_year: 2019\n"
    )
    assert [(g.name, g.start_year, g.end_year) for g in gens] == [("A", 2013, 2018), ("B", 2019, None)]
    assert gens[0].covers(2015) and not gens[0].covers(2019) and gens[1].covers(2030)
    assert parse_generations("") == []
    assert parse_generations("references: []") == []
    with pytest.raises(ObdbError):
        parse_generations("generations: [unclosed")


class MemStore:
    def __init__(self):
        self.data = None
        self.saves = 0

    async def async_load(self):
        return self.data

    async def async_save(self, data):
        self.data = json.loads(json.dumps(data))
        self.saves += 1


async def test_list_repos_paginates_and_filters(hass, aioclient_mock):
    page1 = [{"name": f"Make-M{i}", "default_branch": "main"} for i in range(100)]
    page2 = [{"name": ".github"}, {"name": "Toyota-RAV4", "default_branch": "master"}]
    aioclient_mock.get(f"{API}/orgs/OBDb/repos?per_page=100&page=1", json=page1, headers={"ETag": "e1"})
    aioclient_mock.get(f"{API}/orgs/OBDb/repos?per_page=100&page=2", json=page2)
    c = ObdbClient(async_get_clientsession(hass), MemStore())
    names = await c.list_repos()
    assert len(names) == 101 and ".github" not in names and "Make-M0" in names and "Toyota-RAV4" in names
    assert aioclient_mock.call_count == 2
    assert c._cache["branches"]["Toyota-RAV4"] == "master"  # default branch learnt from the listing


async def test_caching_etag_and_stale_fallback(hass, aioclient_mock):
    store = MemStore()
    url = f"{RAW}/Toyota-RAV4/main/signalsets/v3/default.json"
    aioclient_mock.get(url, text=load_fixture("obdb_toyota_rav4_excerpt.json"), headers={"ETag": '"abc"'})
    c = ObdbClient(async_get_clientsession(hass), store)
    ss = await c.get_signalset("Toyota-RAV4", None)
    assert ss.commands and aioclient_mock.call_count == 1
    await c.get_signalset("Toyota-RAV4", None)
    assert aioclient_mock.call_count == 1  # served from the fresh cache
    # age the entry: revalidation uses If-None-Match and a 304 keeps the cached body
    for entry in c._cache.values():
        entry["ts"] = (datetime.now(UTC) - timedelta(days=3)).isoformat()
    aioclient_mock.clear_requests()
    aioclient_mock.get(url, status=304)
    ss2 = await c.get_signalset("Toyota-RAV4", None)
    assert ss2.commands
    assert aioclient_mock.mock_calls[0][3]["If-None-Match"] == '"abc"'
    # network failure with a stale entry -> stale data, flagged
    for entry in c._cache.values():
        entry["ts"] = (datetime.now(UTC) - timedelta(days=3)).isoformat()
    aioclient_mock.clear_requests()
    aioclient_mock.get(url, status=500)
    ss3 = await c.get_signalset("Toyota-RAV4", None)
    assert ss3.commands and c.stale_used
    # clearing the cache forgets it
    await c.clear_cache()
    with pytest.raises(ObdbError):
        await c.get_signalset("Toyota-RAV4", None)


async def test_rate_limit_is_reported(hass, aioclient_mock):
    aioclient_mock.get(f"{API}/orgs/OBDb/repos", status=403, headers={"X-RateLimit-Remaining": "0"})
    c = ObdbClient(async_get_clientsession(hass), MemStore())
    with pytest.raises(ObdbRateLimited):
        await c.list_repos()


async def test_year_specific_override_file_is_used(hass, aioclient_mock):
    aioclient_mock.get(
        f"{API}/repos/OBDb/Foo-Bar/contents/signalsets/v3",
        json=[{"name": "default.json"}, {"name": "2012-2020.json"}],
    )
    doc = {
        "commands": [
            {
                "hdr": "7E0",
                "rax": "7E8",
                "cmd": {"01": "0C"},
                "freq": 1,
                "signals": [{"id": "OLD", "path": "E", "name": "Old", "fmt": {"len": 8}}],
            }
        ]
    }
    aioclient_mock.get(f"{RAW}/Foo-Bar/main/signalsets/v3/2012-2020.json", text=json.dumps(doc))
    aioclient_mock.get(f"{RAW}/Foo-Bar/main/signalsets/v3/default.json", text=json.dumps({"commands": []}))
    c = ObdbClient(async_get_clientsession(hass), MemStore())
    ss = await c.get_signalset("Foo-Bar", 2015)
    assert ss.file == "2012-2020.json" and ss.commands[0].signals[0].id == "OLD"
    ss = await c.get_signalset("Foo-Bar", 2025)
    assert ss.file == "default.json"
