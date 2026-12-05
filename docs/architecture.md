# Architecture

Two independent products joined by one documented contract.

```mermaid
flowchart LR
  subgraph Vehicle
    ECU[ECUs\nISO 15765-4 CAN]
  end
  subgraph Device["ESP32-C5 – static ESPHome image"]
    CAN[CanBackend\nTWAI / ESPHome canbus] --> ENG[Engine\nISO-TP + scheduler + decoder]
    ENG --> MODEL[DeviceModel\nconfig, selection, REST model]
    MODEL <--> NVS[(NVS: A/B slots + selection)]
    MODEL --> REST[/api/v1 + web UI/]
    MODEL --> MQ[ESPHome MQTT client\nrun-time settings]
    ESPH[native ESPHome: WiFi, OTA, API,\nmDNS, SNTP, template sensors]
  end
  ECU <--> CAN
  REST <--> HA[Home Assistant\nobd2_vehicle integration]
  MQ --> BROKER[(MQTT broker)]
  HA --> NHTSA[NHTSA vPIC]
  HA --> OBDB[OBDb on GitHub]
  USER[Browser] --> REST
```

- The **firmware** is one image for every vehicle. It polls, decodes, stores and publishes; it never
  needs Home Assistant, a broker, or the internet. Vehicle data arrives at run time.
- The **integration** identifies the vehicle (VIN → NHTSA → user confirmation → OBDb match),
  translates OBDb signals into the device schema, delivers them, and mirrors the device's active
  selection as Home Assistant entities. It never touches firmware or YAML.

## Firmware layers (`firmware/components/obd2`)

| Layer | Files | Depends on |
| --- | --- | --- |
| Pure logic (host-tested) | `core_json_util.h`, `core_pid_config.h`, `core_signal_decoder.h`, `core_isotp.h`, `core_obd_protocol.h`, `core_engine.h`, `core_config_store.h`, `core_mqtt_payload.h`, `core_device_model.h` | C++17 standard library only |
| Hardware abstraction | `can_backend.h`, `can_twai.{h,cpp}`, `can_esphome.h` | ESP-IDF `esp_driver_twai` or ESPHome `canbus` |
| ESPHome glue | `obd2.{h,cpp}`, `obd2_web.{h,cpp}`, `__init__.py`, `web/index.html` | ESPHome |

### Data flow inside the device

1. `Engine::set_config` groups enabled PIDs by request key (`tx, rx, ext, service, pid`), so several
   signals in one response cost one bus request.
2. `Engine::loop` (main loop) picks the most overdue group when ≥ 25 ms have passed since the last
   transaction and nothing is in flight; builds a single-frame request; transmits.
3. CAN frames drained from the HAL feed `Engine::on_can_frame`: ISO-TP reassembly (flow control is
   sent when a first frame arrives), response matching (`parse_response`), decoding of every signal in
   the group, error accounting, back-off.
4. Samples live in `PidState` (value, text, age, errors). REST reads them; MQTT publishes them.
5. HTTP requests become `Job`s executed by the main loop (`DeviceModel::route`) – so configuration
   updates, flash writes and engine rebuilds happen in the same thread that polls the bus.

### Memory (measured/derived)

Image 1 221 562 bytes, 66.6 % of the 1.75 MB OTA slot (ESP32-C5, 4 MB layout; **measured**, compile
log). Heap use at run time was **not measured on hardware**; derived bounds: configuration ≤ ~60 KB
as JSON on the wire, ≈ 40 KB as `PidDef` objects at 200 PIDs, 2 KB RX ring, 1.9 KB flash scratch
chunks (heap-allocated, never on the 4.5 KB httpd stack).

## Integration layers (`custom_components/obd2_vehicle`)

| Module | Role |
| --- | --- |
| `vin.py` | ISO 3779 validation, check digit (mandatory only for North America), model-year candidates |
| `nhtsa.py`, `vehicle.py` | vPIC client/parser; `DecodedVehicle` (raw) vs `ConfirmedVehicle` (user); powertrain classification |
| `matching.py` | normalisation, aliases, variant tokens, match quality |
| `pid_database.py` | OBDb listing/generations/signal sets, year filters, ETag cache |
| `pid_translate.py` | OBDb → device schema, unit mapping, dropped-signal reporting, serialisation + CRC |
| `device_client.py` | REST client, error mapping, acknowledgement verification |
| `config_flow.py` | setup/options flow (device → VIN → decode → vehicle → source → signals → deliver) |
| `coordinator.py`, `sensor.py`, `binary_sensor.py`, `entity.py` | polling, dynamic entities |
| `diagnostics.py` | redacted diagnostics |

### Entities

Per device: diagnostic sensors (VIN, firmware, configured/active PID counts, last MQTT publication),
binary sensors (interface online, vehicle connected, MQTT connected), and one sensor per PID that is
**enabled on the device** (enumerations become `enum` sensors). Native ESPHome entities from the
device (via the ESPHome integration) overlap deliberately with the diagnostic ones so each channel
is usable alone.

## Out of scope / not implemented

K-Line, J1850; multi-frame requests; reading stored DTCs (`03/07/0A` are read-only but not
needed for PID telemetry and therefore not whitelisted – clearing DTCs, `04`, is forbidden by design); TLS to the broker; MQTT discovery; deep sleep; OTA of anything other
than the ESPHome image; evaluation of OBDb *synthetic* signals.

