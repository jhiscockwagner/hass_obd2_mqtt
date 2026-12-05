"""Vehicle -> OBDb repository matching (synthetic repository lists modelled on real OBDb names)."""

import pytest

from custom_components.obd2_vehicle.matching import (
    Generation,
    MatchQuality,
    canon_make,
    list_make_repos,
    match_vehicle,
    norm,
    repo_powertrain,
    split_repo,
)
from custom_components.obd2_vehicle.vehicle import ConfirmedVehicle, Powertrain

REPOS = [
    "SAEJ1979",
    ".vehicle-template",
    ".github",
    "Toyota-RAV4",
    "Toyota-Camry",
    "Toyota-bZ4X",
    "Ford-F-150",
    "Ford-F-150-Lightning",
    "Ford-Mustang",
    "Ford-Mustang-Mach-E",
    "Ford-Fusion-Hybrid",
    "Chevrolet-Silverado",
    "Chevrolet-Silverado-EV",
    "Chevrolet-Bolt-EV",
    "Kia-Sportage",
    "Kia-Sportage-HEV",
    "Kia-Niro",
    "Kia-EV6",
    "Volkswagen-ID.4",
    "VW-Golf",
    "Mercedes-Benz-S-Class",
    "Hyundai-IONIQ-5",
    "Tesla-Model-3",
    "VauxhallOpel-Corsa-e",
    "Land-Rover-Defender",
]
GENS = {
    "Toyota-RAV4": [Generation("5th", 2019, 2025)],
    "Ford-F-150": [Generation("13th", 2015, 2020), Generation("14th", 2021, None)],
    "Ford-F-150-Lightning": [Generation("1st", 2022, None)],
    "Chevrolet-Silverado": [Generation("4th", 2019, None)],
    "Chevrolet-Silverado-EV": [Generation("1st", 2024, None)],
    "Kia-Sportage": [Generation("5th", 2022, None)],
    "Kia-Sportage-HEV": [Generation("5th", 2022, None)],
    "Hyundai-IONIQ-5": [Generation("1st", 2022, None)],
    "Tesla-Model-3": [Generation("1st", 2017, None)],
}


def car(make, model, year, pt, variant=""):
    return ConfirmedVehicle("1HGCM82633A004352", make, model, year, pt, variant)


def q(result, repo):
    return next(c for c in result.candidates if c.repo == repo).quality


def test_normalisation_and_aliases():
    assert norm("F-150") == "f150" and norm("Mustang Mach-E") == "mustangmache"
    assert canon_make("VOLKSWAGEN") == canon_make("VW") == "volkswagen"
    assert canon_make("MERCEDES-BENZ") == canon_make("Mercedes Benz") == canon_make("mercedes")
    assert canon_make("Vauxhall") == canon_make("Opel") == canon_make("VauxhallOpel")
    assert split_repo("Mercedes-Benz-S-Class", "MERCEDES-BENZ") == "S-Class"
    assert split_repo("Land-Rover-Defender", "Land Rover") == "Defender"
    assert split_repo("Toyota-RAV4", "Ford") is None


def test_repo_powertrain_tokens():
    assert repo_powertrain("RAV4") is None
    assert repo_powertrain("Sportage-HEV") is Powertrain.HEV
    assert repo_powertrain("F-150-Lightning") is Powertrain.BEV
    assert repo_powertrain("Bolt-EV") is Powertrain.BEV
    assert repo_powertrain("Corsa-e") is Powertrain.BEV
    assert repo_powertrain("Fusion-Hybrid") is Powertrain.HEV
    assert repo_powertrain("RAV4-Prime") is Powertrain.PHEV
    assert repo_powertrain("Silverado") is None


def test_conventional_rav4_is_exact():
    r = match_vehicle(car("TOYOTA", "RAV4", 2020, Powertrain.ICE), REPOS, GENS)
    assert q(r, "Toyota-RAV4") is MatchQuality.EXACT
    assert r.suggested.repo == "Toyota-RAV4"
    assert not r.suggested.needs_acknowledgement


@pytest.mark.parametrize("pt", [Powertrain.HEV, Powertrain.PHEV])
def test_rav4_hybrid_is_never_exact_and_needs_consent(pt):
    """The generic RAV4 repository must not be silently selected for a hybrid."""
    r = match_vehicle(car("Toyota", "RAV4", 2021, pt), REPOS, GENS)
    c = next(c for c in r.candidates if c.repo == "Toyota-RAV4")
    assert c.quality is MatchQuality.PARTIAL and c.needs_acknowledgement
    assert r.suggested is None
    assert any("does not distinguish" in x for x in c.reasons)
    assert r.notes and "no" in r.notes[0].lower()


def test_unknown_powertrain_is_partial_not_exact():
    r = match_vehicle(car("Toyota", "RAV4", 2021, Powertrain.UNKNOWN), REPOS, GENS)
    assert q(r, "Toyota-RAV4") is MatchQuality.PARTIAL


def test_ford_f150_variants():
    ice = match_vehicle(car("FORD", "F-150", 2022, Powertrain.ICE), REPOS, GENS)
    assert q(ice, "Ford-F-150") is MatchQuality.EXACT
    assert "Ford-F-150-Lightning" in [c.repo for c in ice.rejected]
    assert not any(c.repo == "Ford-F-150-Lightning" for c in ice.candidates)

    ev = match_vehicle(car("FORD", "F-150 Lightning", 2023, Powertrain.BEV), REPOS, GENS)
    assert q(ev, "Ford-F-150-Lightning") is MatchQuality.EXACT
    assert ev.suggested.repo == "Ford-F-150-Lightning"
    assert q(ev, "Ford-F-150") is MatchQuality.PARTIAL  # base repo is only a fallback

    ev2 = match_vehicle(car("FORD", "F-150", 2023, Powertrain.BEV), REPOS, GENS)  # NHTSA says plain F-150 but BEV
    assert ev2.suggested.repo == "Ford-F-150-Lightning"

    hev = match_vehicle(car("FORD", "F-150", 2023, Powertrain.HEV), REPOS, GENS)
    assert q(hev, "Ford-F-150") is MatchQuality.PARTIAL  # no hybrid repo exists: user must confirm
    assert hev.suggested is None


def test_silverado_ev_vs_conventional():
    conv = match_vehicle(car("CHEVROLET", "Silverado", 2024, Powertrain.ICE), REPOS, GENS)
    assert q(conv, "Chevrolet-Silverado") is MatchQuality.EXACT
    assert [c.repo for c in conv.rejected] == ["Chevrolet-Silverado-EV"]
    ev = match_vehicle(car("CHEVROLET", "Silverado EV", 2024, Powertrain.BEV), REPOS, GENS)
    assert ev.suggested.repo == "Chevrolet-Silverado-EV"
    ev_plain_model = match_vehicle(car("CHEVROLET", "Silverado", 2024, Powertrain.BEV), REPOS, GENS)
    assert ev_plain_model.suggested.repo == "Chevrolet-Silverado-EV"
    assert q(ev_plain_model, "Chevrolet-Silverado") is MatchQuality.PARTIAL


def test_hybrid_named_repo_selected_for_hybrid_only():
    hev = match_vehicle(car("Kia", "Sportage", 2023, Powertrain.HEV), REPOS, GENS)
    assert hev.suggested.repo == "Kia-Sportage-HEV"
    assert q(hev, "Kia-Sportage") is MatchQuality.PARTIAL
    ice = match_vehicle(car("Kia", "Sportage", 2023, Powertrain.ICE), REPOS, GENS)
    assert ice.suggested.repo == "Kia-Sportage"
    assert [c.repo for c in ice.rejected] == ["Kia-Sportage-HEV"]


def test_unknown_powertrain_with_variant_repos_is_ambiguous():
    r = match_vehicle(car("Kia", "Sportage", 2023, Powertrain.UNKNOWN), REPOS, GENS)
    assert {q(r, "Kia-Sportage"), q(r, "Kia-Sportage-HEV")} == {MatchQuality.AMBIGUOUS}
    assert r.suggested is None and r.ambiguous


def test_bev_only_model_is_high_not_exact():
    r = match_vehicle(car("HYUNDAI", "IONIQ 5", 2023, Powertrain.BEV), REPOS, GENS)
    assert q(r, "Hyundai-IONIQ-5") is MatchQuality.HIGH
    assert r.suggested.repo == "Hyundai-IONIQ-5"


def test_year_outside_documented_generations_is_capped():
    r = match_vehicle(car("Toyota", "RAV4", 2014, Powertrain.ICE), REPOS, GENS)
    c = next(c for c in r.candidates if c.repo == "Toyota-RAV4")
    assert c.quality is MatchQuality.PARTIAL and c.year_covered is False
    assert any("no documented generation covers 2014" in x for x in c.reasons)


def test_unknown_year_or_unverifiable_year():
    r = match_vehicle(car("Toyota", "RAV4", None, Powertrain.ICE), REPOS, GENS)
    assert q(r, "Toyota-RAV4") is MatchQuality.PARTIAL
    r = match_vehicle(car("Toyota", "Camry", 2020, Powertrain.ICE), REPOS, GENS)  # repo without generation info
    assert q(r, "Toyota-Camry") is MatchQuality.HIGH
    r = match_vehicle(car("Toyota", "Camry", 2020, Powertrain.ICE), REPOS)  # no generations at all
    assert q(r, "Toyota-Camry") is MatchQuality.HIGH


def test_make_aliases_and_case_insensitivity():
    assert match_vehicle(car("VOLKSWAGEN", "Golf", 2019, Powertrain.ICE), REPOS).candidates[0].repo == "VW-Golf"
    assert match_vehicle(car("volkswagen", "id.4", 2022, Powertrain.BEV), REPOS).candidates[0].repo == "Volkswagen-ID.4"
    assert (
        match_vehicle(car("MERCEDES-BENZ", "S-Class", 2020, Powertrain.ICE), REPOS).candidates[0].repo
        == "Mercedes-Benz-S-Class"
    )
    assert match_vehicle(car("OPEL", "Corsa", 2021, Powertrain.BEV), REPOS).candidates[0].repo == "VauxhallOpel-Corsa-e"
    assert (
        match_vehicle(car("LAND ROVER", "Defender", 2021, Powertrain.ICE), REPOS).candidates[0].repo
        == "Land-Rover-Defender"
    )
    assert match_vehicle(car("toyota", "rav4", 2020, Powertrain.ICE), REPOS, GENS).suggested.repo == "Toyota-RAV4"


def test_no_fuzzy_matching_of_similar_names():
    r = match_vehicle(
        car("Toyota", "RAV", 2020, Powertrain.ICE), REPOS
    )  # 'RAV' is a prefix of 'RAV4' -> family only, never exact
    assert q(r, "Toyota-RAV4") is not MatchQuality.EXACT if any(c.repo == "Toyota-RAV4" for c in r.candidates) else True
    r = match_vehicle(car("Toyota", "Corolla", 2020, Powertrain.ICE), REPOS)
    assert [c.repo for c in r.candidates] == ["SAEJ1979"]


def test_no_match_only_offers_generic_fallback():
    r = match_vehicle(car("Lada", "Niva", 2015, Powertrain.ICE), REPOS)
    assert [c.repo for c in r.candidates] == ["SAEJ1979"]
    assert r.candidates[0].quality is MatchQuality.GENERIC and r.candidates[0].needs_acknowledgement
    assert r.suggested is None and r.notes
    r = match_vehicle(car("", "", None, Powertrain.UNKNOWN), REPOS)
    assert r.candidates[0].quality is MatchQuality.GENERIC


def test_generic_is_never_suggested_over_vehicle_match():
    r = match_vehicle(car("Toyota", "RAV4", 2020, Powertrain.ICE), REPOS, GENS)
    assert r.candidates[-1].repo == "SAEJ1979"
    assert r.suggested.repo == "Toyota-RAV4"


def test_list_make_repos():
    v = car("Ford", "Anything", 2020, Powertrain.UNKNOWN)
    assert list_make_repos(v, REPOS) == [
        "Ford-F-150",
        "Ford-F-150-Lightning",
        "Ford-Fusion-Hybrid",
        "Ford-Mustang",
        "Ford-Mustang-Mach-E",
    ]
