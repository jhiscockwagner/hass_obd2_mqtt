# Device ⇄ Home Assistant communication protocol

This is the contract between the **static ESPHome firmware** and any client (the Home Assistant
`obd2_vehicle` integration, the firmware's own web page, `curl`, a script). It is independent of
the web UI: the UI is just another client of this API.

* Transport: HTTP/1.1, JSON bodies (`Content-Type: application/json`), served by the device on port 80.
* Base path: `/api/v1` (the `1` is the **API version**).
* Verbs: **`GET` and `POST` only.** ESPHome's ESP-IDF web server registers only those two methods,
  so mutating operations are `POST` (see `decisions.md`, D6).
* Discovery: mDNS service `_obd2._tcp` on port 80 with TXT `api_version=1`, `schema_version=1`,
  `path=/api/v1`. The device also remains a normal ESPHome device (native API, `_esphomelib._tcp`).
* Authentication: optional HTTP Basic (`obd2: auth:` in the YAML). When enabled, every `/api/v1/*`
  request and the UI page require it; failures return `401` / `E_AUTH`. Credentials travel in clear
  text on the LAN – use it for accidental-access protection, not as a security boundary.
* Verification status: every example below was produced by running the real firmware logic
  (`tests/firmware/device_sim`, built from the same headers as the firmware) and is exercised by
  `tests/integration/test_contract_firmware.py`.

## Versioning rules

| Number | Meaning | Rule |
|---|---|---|
| `api_version` | shape of the endpoints/envelopes | bumped on any incompatible change; clients must refuse a device whose `api_version` differs from the one they implement |
| `schema_version` | shape of the configuration document | the device accepts exactly the versions it lists; a document with another version is rejected with `E_VERSION` and **nothing changes**. The device never silently interprets a newer schema |
| stored format | on-flash layout | independent of the two above (see below) |

Backward-compatible additions (new response fields, new optional request fields, new endpoints) do
not bump either number; clients must ignore unknown fields, and the device ignores unknown request fields.

## Envelope and error model

Success: `{"ok": true, ...fields}`. Failure:

```json
{"ok": false,
 "error":  {"code": "E_FORBIDDEN_SERVICE", "message": "service 04 is not permitted (read-only whitelist: 01,02,09,21,22)"},
 "errors": [{"code": "E_FORBIDDEN_SERVICE", "path": "pids[0].service", "message": "..."}]}
```

`errors` (optional) lists up to 16 field-level problems with a JSON-path-like `path`.

| Code | HTTP | Meaning |
|---|---|---|
| `E_SCHEMA` | 400 | malformed JSON, wrong types, missing required members |
| `E_VERSION` | 422 | `schema_version` not supported by this firmware |
| `E_TOO_LARGE` | 413 | body > 65 536 bytes or more than 200 PIDs |
| `E_FORBIDDEN_SERVICE` | 422 | a PID uses a diagnostic service outside the read-only whitelist |
| `E_PID_INVALID` | 422 | a PID field fails validation (id, ids, lengths, scaling, interval, …) |
| `E_STORAGE` | 500 | flash write failed – **the previous configuration is still active** |
| `E_BUSY` | 409 | device busy / timed out waiting for the main loop; retry |
| `E_NOT_FOUND` | 404 | unknown endpoint or PID id |
| `E_AUTH` | 401 | credentials missing/wrong |

(`E_ACK` is a *client-side* code: the integration raises it when the device's acknowledgement does
not match what was sent.)

## Endpoints

### `GET /api/v1/info` – identification
```json
{"ok":true,"device_id":"obd2-sim","fw_version":"1.0.0-sim","board":"host-sim","api_version":1,"schema_version":1,
 "limits":{"max_pids":200,"max_config_bytes":65536,"min_interval_s":0.2},
 "services":["01","02","09","21","22"],"capabilities":["config","pids","mqtt","vin","diagnostics"]}
```
`device_id` is the ESPHome node name and is the stable identity used for Home Assistant unique ids.

### `GET /api/v1/status` – runtime status
```json
{"ok":true,"device_id":"obd2-sim","fw_version":"1.0.0-sim","uptime_s":16,
 "obd":{"connected":true,"addressing":"11bit","vin":"1HGCM82633A004352","last_response_age_ms":900},
 "can":{"state":"active","bitrate":500000,"listen_only":false,"frames_rx":14,"frames_tx":14,"tx_failures":0},
 "pids":{"configured":2,"enabled":2,"request_groups":2},
 "config_hash":"330a9659","config_generation":2,
 "mqtt":{"enabled":false,"connected":false,"publish_count":0,"publish_failures":0,"last_publish_age_ms":null,"last_topic":""},
 "wifi":{"connected":false,"ip":"","ssid":"","rssi":0}}
```
`obd.connected` = a valid ECU response arrived within the last 10 s. `can.state` is the controller
state or `detecting (listen-only)` / `detecting (probing)` during bit-rate detection.

### `GET /api/v1/vehicle`
VIN as read from the vehicle (`vin_from_vehicle:true`) or, failing that, the one in the stored
configuration; the configured vehicle block; the CAN ids that answered; the J1979 "supported PIDs
00–1F" bitmap.

### `POST /api/v1/vin/read`
Asks the device to read the VIN again (service `09 02`). Returns `{"ok":true,"requested":true}`;
read the result with `GET /vehicle` a few seconds later.

### `POST /api/v1/config` – deliver a configuration
Query parameters (flags, `1`/`true`):

| Flag | Effect |
|---|---|
| `dry_run=1` | full validation, **no** persistence, no state change |
| `apply_defaults=1` | take the `enabled` flags from the document instead of preserving the device's selection |

Request body = a **configuration document** (below). Semantics:

1. Parse and validate the **whole** document. Any error → `4xx`, **nothing is touched**.
2. Unless `apply_defaults`, the device's current enable/disable choice is carried over **by PID id**;
   PIDs it has not seen before take the document's `enabled` default.
3. Flash is written crash-safely: definitions to the inactive A/B slot (skipped entirely if the
   definition hash is unchanged), then the selection record. If any write fails the device
   rolls back and answers `E_STORAGE`; RAM and flash still hold the old configuration.
4. Only after everything is on flash is the new configuration activated.

Success:
```json
{"ok":true,"received_bytes":851,"body_crc32":"28b1f7e1","config_hash":"330a9659","pid_count":2,
 "enabled_count":2,"preserved_selection":0,"dry_run":false,"persisted":true,"flash_written":true}
```
* `received_bytes` / `body_crc32` (IEEE CRC-32 of the exact request bytes, 8 lower-case hex digits)
  let the client prove the device saw what it sent.
* `persisted:true` is the acknowledgement that the data is on flash. Clients must treat anything
  else (including a missing field) as a failed delivery.
* `config_hash` = CRC-32 of the canonical *definitions* (enabled flags excluded): it changes when
  definitions change and is unaffected by selection changes.

Failure example (`HTTP 422`):
```json
{"ok":false,"error":{"code":"E_FORBIDDEN_SERVICE","message":"service 04 is not permitted (read-only whitelist: 01,02,09,21,22)"},
 "errors":[{"code":"E_FORBIDDEN_SERVICE","path":"pids[0].service","message":"service 04 is not permitted (read-only whitelist: 01,02,09,21,22)"}]}
```

### `GET /api/v1/config`
`{"ok":true,"config_hash":"…","config":{…configuration document with the device's current enabled flags…}}`

### `GET /api/v1/pids` – selection, values, statistics
One entry per configured PID (extract, 2 PIDs):
```json
{"id":"RPM","name":"Engine RPM","group":"Engine.Generic","unit":"rpm","device_class":null,"state_class":"measurement",
 "enabled":true,"interval_s":1,"service":"01","pid":"0C","tx":"7E0","rx":"7E8",
 "state":{"has_value":true,"value":1726,"text":null,"age_ms":900,"error":"","ok_count":6,"error_count":0},
 "stats":{"requests":6,"ok":6,"timeouts":0,"negative":0,"malformed":0,"last_error":""}}
```
`state.value` is `null` when the decoded value was a "no data" sentinel; `text` carries the label
for enumerations (those PIDs also list `options`). Top level: `config_hash`, `configured`,
`enabled`, `selection_persisted`.

### `POST /api/v1/pids` and `POST /api/v1/pids/{id}` – change the device selection
```json
{"enabled": ["RPM","ECT"]}                 // exact set; every other PID becomes disabled
{"set": {"RPM": true, "VSS": false}}       // partial update
```
`POST /pids/{id}` takes `{"enabled": true|false}`. Unknown ids → `404 E_NOT_FOUND` and *nothing*
changes. Only the selection record (one 1.9 KB flash chunk) is written; identical requests do not touch flash.
Authority rule: the device owns the selection; Home Assistant reads it back on every poll and never
overwrites it unless the user asks (`apply_defaults`).

### `GET /api/v1/diagnostics`
System (heap, reset reason), CAN controller (TEC/REC, bus errors, dropped frames), storage
(load status, active slot, generation, damaged-slot flag), last API error, and the most recent
40 communication events (timeouts, negative responses, protocol errors) with ages.

### `GET|POST /api/v1/mqtt` – broker settings
```json
{"enabled":true,"host":"192.168.1.5","port":1883,"username":"","password":"…","topic_prefix":"obd2",
 "publish_interval_s":10,"retain_telemetry":false}
```
`POST` accepts any subset (omitted fields keep their value; the stored password is never returned –
`GET` shows `password_set`). Validation errors → `400 E_SCHEMA` and nothing changes.

## Configuration document (schema_version 1)

```json
{
 "schema_version": 1,
 "vehicle": {"vin":"1HGCM82633A004352","make":"Honda","model":"Accord","year":2003,
             "variant":"EX-V6","source":"obdb:SAEJ1979","match":"generic"},
 "pids": [{
   "id":"RPM","name":"Engine RPM","group":"Engine.Generic",
   "tx":"7E0","rx":"7E8","ext":null,
   "service":"01","pid":"0C",
   "bit_start":0,"bit_len":16,"mul":1,"div":4,"add":0,"signed":false,"le":false,
   "null_min":null,"null_max":16383.5,
   "unit":"rpm","device_class":null,"state_class":"measurement",
   "interval_s":1,"enabled":true
 }]
}
```

| Field | Rules |
|---|---|
| `vehicle.*` | informational; stored and echoed, `match` = quality the integration assigned (`exact`, `high`, `partial`, `generic`, `manual`, …) |
| `id` | `[A-Za-z0-9_.-]`, 1–48, unique in the document; **the stable key** (selection, HA unique ids) |
| `name` / `group` | display strings (≤ 96 / 64) |
| `tx`, `rx` | request / response CAN id as hex: 1–3 digits (11-bit) or exactly 8 digits (29-bit); both the same width |
| `ext` | `null` or 2 hex digits: ISO-TP *extended addressing* byte placed first in every frame |
| `service` | 2 hex digits, **must be one of `01 02 09 21 22`** (read-only whitelist) → else `E_FORBIDDEN_SERVICE` |
| `pid` | request bytes after the service: `01`/`09` 1 byte, `02`/`22` 2 bytes, `21` 1–2 bytes |
| `bit_start`, `bit_len` | field position **MSB-first, counted from the first data byte after the service+pid echo**; length 1–32; field must lie within 256 bytes |
| `mul`, `div`, `add` | `value = raw × mul / div + add` (`div ≠ 0`, all finite) |
| `signed` | two's-complement on `bit_len` bits |
| `le` | byte-swap the field (OBDb `blsb`); needs byte alignment |
| `null_min`, `null_max` | "no data" sentinels in **scaled** units: value ≥ `null_max` or ≤ `null_min` is reported as `null` (interpretation inferred from OBDb data, not from a published spec) |
| `unit`, `device_class`, `state_class` | Home Assistant presentation hints (≤16 chars / lower-case tokens) |
| `interval_s` | 0.2 … 86400 s; requests that share (`tx`,`rx`,`ext`,`service`,`pid`) are sent once at the shortest interval |
| `enabled` | default selection (see authority rule) |
| `map` | optional `{"<integer raw value>": "label"}` for enumerations (≤ 64 entries) |

Limits: 200 PIDs, 65 536 bytes. Unknown members are ignored.

## On-flash format (informational)

ESPHome preferences (NVS), 1 920-byte chunks. Slot A header @0 / data @1…, slot B header @100 /
data @101…, selection @200, MQTT settings @210, last good CAN bit rate @220. A header carries
magic, *storage format version* (currently 1), generation, length and CRC-32s of header and payload;
the header is written **last**. An unknown storage format version or a CRC mismatch makes the slot
invalid; the other slot (older generation) is used and flagged in diagnostics. A stored document
whose `schema_version` this firmware does not support is *not* run and *not* erased
(`load_status: stored_config_rejected`). No migrations exist yet (there is only schema 1); the
mechanism for adding them is the version check in `DeviceModel::load()`.

## MQTT telemetry

Topics (`<prefix>` and broker are set via `/api/v1/mqtt` or the web UI; `<id>` = `device_id`):

| Topic | Retained | Payload |
|---|---|---|
| `<prefix>/<id>/availability` | yes (also the LWT) | `online` / `offline` |
| `<prefix>/<id>/vehicle` | yes | `{"schema":1,"device_id":…,"vin":…,"make":…,"model":…,"year":…,"variant":…,"source":…}` |
| `<prefix>/<id>/status` | yes, every 60 s | `{"schema":1,"device_id":…,"fw_version":…,"obd":{"connected":…,"addressing":…},"uptime_s":…,"pids":{"configured":…,"enabled":…},"config_hash":…,"vin":…,"mqtt_connected":…,"can":{…}}` |
| `<prefix>/<id>/telemetry` | optional (`retain_telemetry`) | below |

```json
{"schema":1,"device_id":"obd2-sim","ts":1700000000,"uptime_s":123,
 "values":{"RPM":{"value":1726,"unit":"rpm","age_ms":420},
           "GEAR":{"value":2,"text":"Drive","unit":"","age_ms":900}}}
```
`ts` is Unix time (`null` until SNTP has synchronised); `age_ms` is the time since the value was
measured. Disabled PIDs are never published; invalid samples are `null`. Nothing is published while
no enabled PID has a value. The broker is optional: polling, the REST API and Home Assistant keep
working without it.
