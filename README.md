# ESPHome OBD-II interface + Home Assistant integration

A plug-in OBD-II telemetry device built on **ESPHome**, and a **HACS-installable Home Assistant
integration** that identifies your car from its VIN, finds the right signal definitions in the
[OBDb](https://github.com/OBDb), and manages the device – without ever flashing, compiling or
reconfiguring firmware.

## What you get

| **Firmware** (`firmware/`) | One static ESPHome image for the WeAct ESP32-C5 CAN-FD OBD-II board. ISO 15765-4 CAN with ISO-TP, automatic bit-rate (500k/250k) and 11/29-bit detection, per-PID polling intervals, run-time PID configuration stored crash-safely in NVS, REST API, local web UI, MQTT telemetry with LWT, native ESPHome status entities. **Strictly read-only** towards the vehicle. |
| **Integration** (`custom_components/obd2_vehicle`) | Zeroconf/manual setup → VIN (validated) → NHTSA vPIC decode → *you* confirm or correct the vehicle (hybrid/EV variants are never silently merged) → OBDb match with a stated quality → choose signal groups → delivery with acknowledgement → dynamic sensors for the PIDs enabled on the device. |
| **Contract** (`docs/communication_protocol.md`) | Versioned HTTP/JSON API shared by the integration, the web UI and scripts. The firmware is fully usable without Home Assistant. |

```mermaid
flowchart LR
  Car((Vehicle)) <-- CAN --> ESP[ESP32-C5 + ESPHome image]
  ESP <-- REST /api/v1 --> HA[Home Assistant + obd2_vehicle]
  ESP -- MQTT --> Broker[(Broker)]
  Browser --> ESP
  HA --> NHTSA[NHTSA vPIC]
  HA --> OBDb[OBDb]
```

## Quick start

1. **Hardware** – read `docs/hardware.md` (termination, STB pin, 12 V only, battery drain).
2. **Flash the firmware with ESPHome** – see `firmware/README.md`.
   The image is the same for every vehicle.
3. **Install the integration** – HACS → ⋮ → *Custom repositories* → add this repository as an
   *Integration* → install **OBD2 Vehicle** → restart Home Assistant. (Manual: copy
   `custom_components/obd2_vehicle` into `<config>/custom_components/`.)
4. **Add it** – *Settings → Devices & services → Add integration → OBD2 Vehicle* (or accept the
   discovered device). Details and troubleshooting: `docs/home_assistant.md`.
5. Optional: open `http://<device>/` to enable/disable signals, set up MQTT and view diagnostics.

## How the pieces decide things

- **Who owns the PID selection?** The device. Home Assistant delivers definitions and defaults;
  re-sending keeps what you chose on the device unless you ask for a reset.
- **How is the vehicle identified?** VIN → NHTSA → *you confirm* → OBDb. A generic repository for an
  electrified vehicle is graded `partial` and needs an explicit acknowledgement; wrong-variant
  repositories are excluded; the generic SAE J1979 set is always available but labelled `generic`.
- **What if a delivery fails?** The device validates the entire document first and writes
  atomically; on any failure the previous configuration stays active and the flow offers a retry.

## Data licences and attribution

Signal definitions come from the **OBDb** (https://github.com/OBDb) and are licensed
**CC BY-SA 4.0** by their contributors; they are fetched at run time and cached, not bundled. The OBDb
asks anyone shipping a product with its data to contact **support@clutch.engineering** first –
**do that before publishing or distributing this project** (the project owner, not this software, must).
Attribution text used by the integration: *"Vehicle signal definitions from the OBDb
(https://github.com/OBDb), by OBDb contributors, licensed under CC BY-SA 4.0
(https://creativecommons.org/licenses/by-sa/4.0/)."* VIN decoding uses the public NHTSA vPIC API.
WiCAN was studied only as a behavioural reference; no code, binaries or assets were copied.

## Verification status

| Check | Result |
| --- | --- |
| `esphome config obd2.yaml` | valid |
| `esphome compile obd2.yaml` (ESP32-C5, ESPHome 2026.11.2 / ESP-IDF 5.5.6) | **success**, image 1 221 562 B = 66.6 % of the OTA slot, no warnings from this code |
| `esphome compile` of the ESP32-S3 + ESPHome-`canbus` HAL variant | **success** (compile only) |
| Firmware core host tests (`tests/firmware`, g++ with ASan/UBSan) | 56 tests / 923 checks pass |
| Integration tests (`tests/integration`, pytest-homeassistant-custom-component 0.13.375, HA 2026.10.4) | 129 pass |
| Contract tests (integration ⇄ the real firmware model via `device_sim`) | pass (part of the 129) |
| `ruff check`, `ruff format --check`, `mypy custom_components` | clean |
| Manifest vs Home Assistant core's hassfest schema (`core/` checkout) | valid |
| HACS layout/metadata checks (own test) | pass |
| Web UI script syntax (`node --check`) | OK; no browser run |
| Real hardware / vehicle / live MQTT broker / full hassfest + HACS actions | **not run** – see `docs/development.md` for the hardware-in-the-loop plan |

Run everything that can be run offline: `scripts/check_all.sh` (add `--firmware-build` to recompile).

## Repository layout

```
firmware/esphome/         obd2.yaml, boards/weact_esp32c5_canfd.yaml, secrets.yaml.example, variants/
firmware/components/obd2/ the ESPHome external component (core_*.h = hardware-independent logic)
custom_components/obd2_vehicle/   the Home Assistant integration
tests/firmware/           host C++ tests + device_sim (firmware model for contract tests)
tests/integration/        pytest suites, fixtures
docs/                     architecture, protocol, hardware, development, Home Assistant guide
decisions.md              architectural decision log (mandatory reading for custom-component choices)
```

Licence: MIT (code). OBDb data: CC BY-SA 4.0 (not part of this repository).
