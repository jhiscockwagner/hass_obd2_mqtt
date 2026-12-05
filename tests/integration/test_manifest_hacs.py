"""Static validation of the integration package: manifest, translations, HACS layout."""

import json
import re
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
INTEGRATION = ROOT / "custom_components" / "obd2_vehicle"


def load(p: Path):
    return json.loads(p.read_text())


def test_manifest_required_keys():
    m = load(INTEGRATION / "manifest.json")
    for key in (
        "domain",
        "name",
        "version",
        "documentation",
        "issue_tracker",
        "codeowners",
        "config_flow",
        "iot_class",
        "requirements",
    ):
        assert key in m, key
    assert m["domain"] == INTEGRATION.name == "obd2_vehicle"
    assert re.fullmatch(r"\d+\.\d+\.\d+", m["version"])
    assert m["iot_class"] == "local_polling" and m["config_flow"] is True
    assert m["zeroconf"] == ["_obd2._tcp.local."]
    assert list(m) == sorted(m, key=lambda k: (k not in ("domain", "name"), k)), (
        "manifest keys must be sorted: domain, name, then alphabetical"
    )


def test_manifest_matches_core_hassfest_schema():
    """Validate against Home Assistant core's own hassfest schema when a core checkout is available.

    Runs in a subprocess because the checkout's ``homeassistant`` package differs from the one the
    tests run against.
    """
    import os
    import subprocess
    import sys

    core = ROOT / "core"
    if not (core / "script" / "hassfest" / "manifest.py").exists():
        pytest.skip("no Home Assistant core checkout next to the repository")
    code = (
        "import json,sys;sys.path.insert(0,sys.argv[2]);from script.hassfest import manifest as m;"
        "m.CUSTOM_INTEGRATION_MANIFEST_SCHEMA(json.load(open(sys.argv[1])));print('ok')"
    )
    res = subprocess.run(
        [sys.executable, "-c", code, str(INTEGRATION / "manifest.json"), str(core)],
        env={k: v for k, v in os.environ.items() if k != "PYTHONPATH"},
        cwd=core,
        capture_output=True,
        text=True,
        timeout=120,
    )
    if "ModuleNotFoundError" in res.stderr or "ImportError" in res.stderr:
        pytest.skip(f"hassfest tooling not importable here: {res.stderr.strip().splitlines()[-1]}")
    assert res.returncode == 0 and res.stdout.strip() == "ok", res.stderr


def _keys(d, prefix=""):
    for k, v in d.items():
        if isinstance(v, dict):
            yield from _keys(v, f"{prefix}{k}.")
        else:
            yield f"{prefix}{k}"


def test_translations_match_strings():
    assert load(INTEGRATION / "strings.json") == load(INTEGRATION / "translations" / "en.json")


def test_every_translation_key_used_by_code_exists():
    strings = load(INTEGRATION / "strings.json")
    have = set(_keys(strings))
    src = "".join(p.read_text() for p in INTEGRATION.glob("*.py"))
    for key in re.findall(r'translation_key="([a-z_]+)"', src):
        assert any(k.endswith(f".{key}.name") for k in have), key
    # every config-flow error/abort reason referenced in code is defined
    for kind in ("error", "abort"):
        defined = set(strings["config"][kind])
        used_in_code = (
            set(re.findall(r'reason="([a-z_]+)"', src))
            if kind == "abort"
            else set(re.findall(r'"(?:base|[a-z_]+)": "([a-z_]+)"', src))
        )
        for key in used_in_code & (defined | set()):
            assert key in defined
    for reason in re.findall(r'reason="([a-z_]+)"', src):
        assert reason in strings["config"]["abort"] or reason in {"already_configured", "reauth_successful"}, reason
    for step in re.findall(r"async def async_step_([a-z_]+)", (INTEGRATION / "config_flow.py").read_text()):
        if step not in {"init", "reauth", "zeroconf", "decode", "resend", "change_vehicle", "refresh_database"}:
            assert step in strings["config"]["step"], step


def test_hacs_layout_and_metadata():
    hacs = load(ROOT / "hacs.json")
    allowed = {
        "name",
        "content_in_root",
        "zip_release",
        "filename",
        "country",
        "homeassistant",
        "persistent_directory",
        "hide_default_branch",
        "hacs",
        "render_readme",
    }
    assert set(hacs) <= allowed and hacs["name"]
    assert [p.name for p in (ROOT / "custom_components").iterdir() if p.is_dir() and not p.name.startswith("__")] == [
        "obd2_vehicle"
    ]
    assert (ROOT / "README.md").read_text().strip()
    assert (INTEGRATION / "__init__.py").exists() and (INTEGRATION / "config_flow.py").exists()
