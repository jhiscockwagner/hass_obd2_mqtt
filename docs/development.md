# Development and test guide

## Environments

| Purpose | Setup |
| --- | --- |
| Firmware build | `uv venv .venv --python 3.14 && uv pip install --python .venv/bin/python esphome` (tested: ESPHome 2026.11.2, ESP-IDF 5.5.6) |
| Integration tests | `uv venv .venv-ha --python 3.14 && uv pip install --python .venv-ha/bin/python pytest-homeassistant-custom-component ruff mypy` (tested: HA 2026.10.4) |
| Host firmware tests | `g++` ≥ 11 with ASan/UBSan |
| Optional | a Home Assistant core checkout in `core/` enables the manifest-vs-hassfest test |

`scripts/check_all.sh [--firmware-build]` runs everything below that needs no hardware.

## Layout of the tests

- `tests/firmware/test_core.cpp` – JSON parser/writer, configuration validation (all non-whitelisted
  service ids, bad fields, limits, extended ids), decoding (scaling, signed/unsigned, little-endian,
  null sentinels, enumerations), ISO-TP (single/multi-frame, sequence errors, overflow, extended
  addressing), response parsing/NRCs, VIN extraction, the polling engine against a simulated ECU
  (decoding, multi-frame VIN, intervals/bus load, `responsePending`, timeouts + back-off + recovery,
  negative responses, malformed responses, TX failure, rebuild, 29-bit detection), MQTT payloads,
  crash-safe storage (round trip, no rewrite when unchanged, slot alternation, **power cut at every
  write**, corruption fallback, unknown format).
- `tests/firmware/test_device_model.cpp` – the REST contract (all endpoints, validation failures leave
  state untouched, selection ownership, MQTT settings, storage faults, boot with corrupt/future flash).
- `tests/firmware/device_sim.cpp` – the firmware model behind a stdin/stdout protocol with
  file-backed "flash" (supports reboot and write-fault injection) and a built-in ECU.
- `tests/integration/` – VIN, NHTSA parsing/client, matching (hybrid/EV/ICE disambiguation, aliases,
  generations, no-fuzzy), OBDb parsing/filters/cache/ETag/rate-limit, translation (every unit mapping
  is validated against Home Assistant's `DEVICE_CLASS_UNITS`), device client, **contract tests against
  `device_sim`**, config/options flow (driven through the real firmware model), entities (dynamic
  creation, unique-id stability, availability, removal, enum sensors, diagnostics), manifest/HACS.
  All network access is mocked (`aioclient_mock`); no live NHTSA/GitHub call is made by any test.

## Results of the last run (this repository, offline)

| Command | Result |
| --- | --- |
| `make -C tests/firmware test` | 40 + 16 tests, 923 checks, 0 failures |
| `pytest tests/integration` | 129 passed |
| `ruff check .`, `ruff format --check`, `mypy custom_components` | clean |
| `esphome config firmware/esphome/obd2.yaml` | valid |
| `esphome compile firmware/esphome/obd2.yaml` | success (ESP32-C5) |
| `esphome compile firmware/esphome/variants/obd2_esp32s3_canbus.yaml` | success (HAL variant, compile only) |

## What has **not** been run – hardware-in-the-loop (HIL) test plan

Do these in order; stop at the first failure.

### A. Bench, no vehicle (needs a second CAN node: USB-CAN adapter + `python-can`/`isotp`, 120 Ω at each end)
1. Flash via USB; confirm Wi-Fi join, web UI loads (`http://<name>.local/`), `/api/v1/info`.
2. **CAN loopback/wiring**: with the second node sending frames, check *Diagnostics → CAN* counters; confirm TX/RX pin assignment and transceiver STB behaviour.
3. **Bit-rate detection**: run the second node at 500 k, then 250 k, then silent. Expect lock via listen-only, then active probe fallback; confirm the node never transmits while listen-only (scope/analyser).
4. **ISO-TP responder** (second node emulating an ECU): single-frame PID `01 0C`; multi-frame `09 02`; a 7F…78 pending sequence; NRC `31`; a silent ECU; a malformed echo. Compare values with the host tests; check back-off timing on the analyser (≥25 ms spacing, exponential silence back-off, ≥10 min after NRC `31`).
5. **Bus-off**: short CAN-H/L briefly; expect `bus_off` state, one recovery attempt per second, polling resumes.
6. **Persistence**: deliver a configuration, toggle PIDs in the UI, power-cycle (pull USB at random moments during a POST to exercise the A/B commit – repeat ≥ 50 times), confirm either the old or the new configuration is intact and the selection restored; read `Diagnostics → Configuration storage`.
7. **Flash wear check**: toggle a PID 100× and verify via logs/IDF `nvs` stats that only the selection chunk is rewritten; re-POST an identical config and confirm `flash_written:false`.
8. **MQTT** (mosquitto): configure from the UI; verify LWT (`offline` on power pull, `online` on connect), retained `vehicle`/`status`, telemetry cadence and payload against `docs/communication_protocol.md`, broker outage and reconnection while polling continues, wrong credentials.
9. **Heap/stack**: leave 24 h with 200 PIDs enabled, watch `free heap`/`min free heap`; run the REST API with large configs repeatedly (watch for the httpd 4.5 KB stack and heap fragmentation).
10. **Web server coexistence**: confirm `captive_portal` fallback AP and the OBD2 UI do not interfere (they share port 80).
11. **OTA**: ESPHome OTA update with stored configuration; configuration must survive.

### B. In a vehicle (only after A, with the supply/termination checks of `docs/hardware.md`)
1. Measure CAN-H↔CAN-L resistance on the unpowered board (must not be 60/120 Ω); measure supply at pin 16 with the engine off/cranking.
2. Plug in with ignition on: expect bit-rate detection, `obd.connected`, VIN read, `supported_pids_00_1f`.
3. Configure the SAE J1979 set; compare RPM/speed/coolant to the dashboard. Then a manufacturer set; compare with a known-good tool; verify negative responses are handled quietly.
4. Verify the vehicle does not log new DTCs or wake modules unexpectedly; check battery drain overnight (and decide on unplugging/switched supply).
5. Hybrid/EV: confirm the matching quality shown by Home Assistant is honest for your exact variant.

### C. Home Assistant (needs a running HA instance)
Zeroconf discovery on a real network; the config flow UI rendering of the multi-line descriptions;
re-auth flow; HACS install from a GitHub repository (and the HACS/hassfest GitHub Actions, which also
check repository topics/description and brand registration – none of that is checked offline).

## Adding a board

Copy `firmware/esphome/boards/weact_esp32c5_canfd.yaml`, change the substitutions, `include` it from a
copy of `obd2.yaml`. For non-TWAI-FD chips or SPI controllers use `canbus_id:` instead of the pins.

## Adding a protocol

Implement the request/response framing behind `Engine`'s hooks (see `core_engine.h`): a protocol needs
`can_send`-like transmit, a way to feed received payloads to `parse_response`-like logic, and a
detection step in `OBD2Component::service_can_`. K-Line would additionally need a UART transceiver.
