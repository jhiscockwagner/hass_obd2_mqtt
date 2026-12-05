#!/usr/bin/env bash
# Runs every automated check that does not need hardware.  Usage: scripts/check_all.sh [--firmware-build]
set -euo pipefail
cd "$(dirname "$0")/.."
PY=${PY:-.venv-ha/bin/python}
echo "== firmware host tests (g++, ASan/UBSan) =="
make -C tests/firmware test
echo "== python lint / format / types =="
$PY -m ruff check .
$PY -m ruff format --check custom_components tests firmware/components/obd2/__init__.py
$PY -m mypy custom_components
echo "== integration tests (incl. contract tests against the firmware model) =="
$PY -m pytest tests/integration -q -p no:cacheprovider
echo "== ESPHome YAML validation =="
(cd firmware/esphome && ../../.venv/bin/esphome config obd2.yaml > /dev/null && echo "obd2.yaml: valid")
if [[ "${1:-}" == "--firmware-build" ]]; then
  echo "== ESPHome compile (ESP32-C5) =="
  (cd firmware/esphome && ../../.venv/bin/esphome compile obd2.yaml)
  echo "== ESPHome compile (ESP32-S3 + ESPHome canbus HAL variant) =="
  (cd firmware/esphome/variants && ../../../.venv/bin/esphome compile obd2_esp32s3_canbus.yaml)
fi
echo "ALL CHECKS PASSED"
