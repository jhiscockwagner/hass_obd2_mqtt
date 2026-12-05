# Firmware (ESPHome)

A **static** ESPHome image. It contains no vehicle-specific data; PID definitions arrive at run
time (Home Assistant integration, the REST API or the web UI) and are stored in flash. You install
it like any other ESPHome device – Home Assistant never compiles, uploads or edits it.

## Supported hardware



| Board | WeAct Studio CANFD Dev Board V1 (ESP32-C5-WROOM-1) with OBD-II plug – pin map in `esphome/boards/weact_esp32c5_canfd.yaml` |
| SoC | **ESP32-C5 only** for the native on-chip CAN backend (ESP-IDF framework). Other chips can use the `canbus_id:` HAL option with any ESPHome `canbus` platform (compile-tested on ESP32-S3, fixed bit rate, never run) |
| Required peripherals | CAN transceiver on GPIO23/24, OBD-II connector (CAN-H pin 6, CAN-L pin 14, +12 V pin 16, GND 4/5), Wi-Fi |
| Optional | GPIO1 supply-voltage divider (sensor), GPIO27 LED (unused), GPIO28 key (read only) |

**Read `docs/hardware.md` first** – bus termination, the unconfirmed STB wiring, 24 V vehicles and
battery drain are real risks.

## Install (ESPHome Builder / CLI)

1. Install ESPHome ≥ 2026.11 (the Home Assistant add-on works).
2. Copy the `firmware/` folder into your ESPHome config directory **keeping the structure**
   (`esphome/obd2.yaml` refers to `../components` and `boards/…`). Or run from this repository.
3. `cp esphome/secrets.yaml.example esphome/secrets.yaml` and fill in Wi-Fi, OTA password, API key
   (`openssl rand -base64 32`), and optional web password.
4. Validate and build:
```bash
   cd firmware/esphome
   esphome config obd2.yaml
   esphome compile obd2.yaml          # first build downloads ESP-IDF 5.5 (several GB, several minutes)
```
5. Flash: first time over USB (`esphome run obd2.yaml`, or ESPHome Builder → Install → *Plug into
   this computer*), afterwards over the air from the ESPHome dashboard. The same image is used for every car.
6. Adopt the node in the ESPHome integration if you want the native entities (VIN, OBD status,
   PID counts, supply voltage); the REST API and web UI work regardless.

Build output for the reference configuration: `1 221 562` bytes, 66.6 % of one 1.75 MB OTA slot
(4 MB flash layout). Wi-Fi fallback AP + captive portal are enabled so a wrong password never bricks access.

## Using the device

- Web UI: `http://<name>.local/` (or the IP) – Status, PIDs (enable/disable each signal, last values,
  per-PID statistics and errors), MQTT settings with the last-publication time, Diagnostics (CAN
  controller, storage, event log).
- REST API: `docs/communication_protocol.md` (`curl http://<name>.local/api/v1/status`).
- Optional HTTP Basic auth: uncomment `auth:` in `obd2.yaml`.
- The firmware is useful alone: `curl -X POST http://<name>.local/api/v1/config -d @config.json`
  loads a configuration, the web UI selects PIDs, MQTT publishes them.

### MQTT

Set broker/credentials/topic prefix/interval in the web UI (MQTT tab) or `POST /api/v1/mqtt`.
Settings are stored on the device and applied immediately; MQTT is **disabled until you configure
it**. Topics: `<prefix>/<device>/{availability,vehicle,status,telemetry}` (availability is the
retained LWT/birth `online`/`offline`). Payloads: `docs/communication_protocol.md`. Plain TCP only; the
password is stored unencrypted in NVS.

## CAN behaviour

- `bitrate: auto` (default) scans `candidate_bitrates` (500 k, 250 k) – first *listen-only*, then
  actively – and remembers the last good rate. Set `bitrate: 500000` to disable detection.
- One request in flight, ≥ 25 ms apart, back-off when the car is asleep, long back-off on
  "not supported" answers. Only services `01 02 09 21 22` can ever be sent.
- Ignition off: the device keeps probing at most every 30 s. It never wakes ECUs deliberately beyond
  those probes, but a permanently attached device still draws current (`docs/hardware.md`).

## Tests

`make -C tests/firmware test` runs the hardware-independent core under ASan/UBSan: framing,
decoding, validation, polling against a simulated ECU, crash-safe storage (power cut at every write),
the whole REST model and MQTT payloads. See `docs/development.md` for the on-hardware test plan.
