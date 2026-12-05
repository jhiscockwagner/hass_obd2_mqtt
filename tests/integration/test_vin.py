"""VIN validation."""

import pytest

from custom_components.obd2_vehicle.vin import compute_check_digit, normalize_vin, validate_vin


def test_valid_north_american_vin():
    r = validate_vin("1HGCM82633A004352")
    assert r.valid and r.format_ok and r.check_digit_applicable and r.check_digit_ok
    assert 2003 in r.model_year_candidates


def test_normalizes_case_and_separators():
    assert normalize_vin(" 1hgcm 8263-3a004352 ") == "1HGCM82633A004352"
    assert validate_vin("1hgcm82633a004352").valid


@pytest.mark.parametrize("vin", ["", "1HGCM82633A00435", "1HGCM82633A0043521"])
def test_wrong_length(vin):
    r = validate_vin(vin)
    assert not r.valid and not r.format_ok


@pytest.mark.parametrize("bad", "IOQ")
def test_forbidden_letters(bad):
    r = validate_vin(f"1HGCM8263{bad}A004352")
    assert not r.format_ok and "invalid characters" in r.errors[0]


def test_check_digit_mismatch_is_an_error_for_north_america():
    r = validate_vin("1HGCM82643A004352")  # check digit changed 3 -> 4
    assert r.format_ok and r.check_digit_applicable and r.check_digit_ok is False
    assert not r.valid
    assert "expected 3" in r.errors[0]


def test_check_digit_mismatch_is_only_a_warning_elsewhere():
    r = validate_vin("WVWZZZ1JZXW000001")  # German VIN: check digit not mandatory
    assert r.format_ok and not r.check_digit_applicable
    assert r.valid and r.warnings


def test_check_digit_x():
    # compute the digit for a synthetic VIN and make sure 'X' is produced when remainder is 10
    base = "1M8GDM9A_KP042788"
    for fill in "0123456789ABCDEFGHJKLMNPRSTUVWXYZ":
        vin = base.replace("_", fill)
        if compute_check_digit(vin) == "X":
            assert validate_vin(vin[:8] + "X" + vin[9:]).valid
            break
    else:  # pragma: no cover
        pytest.fail("no X case found")
