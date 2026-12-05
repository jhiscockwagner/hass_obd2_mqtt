# Home Assistant integration – installation and use

Requires Home Assistant 2026.10 or newer (tested with 2026.10.4) and a device running the OBD2
firmware (`firmware/README.md`) that Home Assistant can reach on port 80.

## Install

**HACS (recommended).** HACS → three-dot menu → *Custom repositories* → add the URL of this
repository, category **Integration** → *OBD2 Vehicle* → *Download* → restart Home Assistant.
(HACS metadata: `hacs.json`; the integration lives in `custom_components/obd2_vehicle`.)

**Manual.** Copy `custom_components/obd2_vehicle` into `<config>/custom_components/` and restart.

## Set up

*Settings → Devices & services → Add integration → "OBD2 Vehicle".* A device announcing
`_obd2._tcp` is offered automatically; otherwise enter its host (and port, and credentials if you
enabled `auth:` on the device).

1. **Device** – the integration reads `/api/v1/info` and refuses firmware whose API/schema version
   differs from its own (`incompatible_device`).
2. **VIN** – pre-filled from the vehicle when the device could read it (service `09 02`). Type it if
   not. Validation: 17 characters, no `I O Q`; **North-American VINs must pass the check digit** –
   a mismatch is an error you can override explicitly. The *"read again"* box asks the device to
   re-read it from the car (ignition on).
3. **Decode** – NHTSA vPIC. If the service is unreachable you are not blocked: the form simply opens empty.
4. **Confirm the vehicle** – you see everything vPIC returned (make, model, year, trim, engine, fuel,
   electrification, drive, body) plus *what is uncertain* (blank fields, partial decode codes, an
   assumed conventional engine because vPIC reports no electrification). **Correct any field**: make,
   model, year, powertrain (combustion / mild hybrid / hybrid / plug-in hybrid / electric / fuel cell /
   not sure), free-text variant. Your answers are stored separately from the raw vPIC record and
   *only they* select the signals.
5. **Choose the signal source** – OBDb repositories ranked as `exact`, `high`, `partial`,
   `ambiguous`, `generic`:
  - `exact`/`high` are pre-selected; anything else needs the acknowledgement box. E.g. a RAV4 Hybrid
     against the generic `Toyota-RAV4` repository is `partial` because OBDb does not label powertrains;
     an F-150 Lightning selects `Ford-F-150-Lightning`; wrong-variant repositories are excluded and listed.
  - *Another repository for this make…* lets you pick any repo of that make (always unverified).
  - `SAEJ1979` = standard OBD-II PIDs that most cars support; clearly labelled generic.
6. **Choose signal groups** – grouped by OBDb path ("Battery", "Engine.Generic", …), with counts and
   how many signals had to be dropped (synthetics, forbidden services, unsupported formats). The device
   holds at most 200; groups with recommended signals are pre-selected within that budget.
   Individual signals are enabled/disabled afterwards on the device's web page.
7. **Delivery** – dry-run validation, then the real delivery; the integration checks the device's
   acknowledgement (CRC of the received bytes and `persisted: true`). On any error the form shows the
   device's message, **the device keeps its previous configuration**, and you can retry or go back.

## What you get

- Device *<year make model>* with diagnostic sensors – VIN, firmware version, configured/active PID
  counts, last MQTT publication – and connectivity binary sensors: *Interface online*, *Vehicle
  connected*, *MQTT connected*.
- One sensor per PID that is **enabled on the device**, with unit/device class/state class; enumerations
  become `enum` sensors. Unique ids are `<device id>_pid_<pid id>`: stable across restarts, reloads and
  re-deliveries. Disabling a PID on the device makes its entity *unavailable* (not deleted); a PID that
  leaves the delivered definition set is removed from the entity registry.
- Polling: two REST requests every 30 s regardless of how many PIDs exist; per-PID bus polling is
  done by the device at each PID's own interval.

## Options (⚙ on the integration)

- **Re-send the signal configuration** – delivers the stored vehicle/selection again; the device keeps
  its own enable/disable choices unless you tick *reset*.
- **Change vehicle or signals** – runs steps 2–7 again (takes the new defaults).
- **Refresh the OBDb cache** – clears the cached GitHub data (cache TTL is 24 h; stale data is used if
  GitHub is unreachable; GitHub's unauthenticated limit is 60 requests/h).

Diagnostics download redacts host, credentials, VIN and SSID.

## Troubleshooting

| Symptom | Cause / fix |
| --- | --- |
| "Could not reach the device" | wrong host/port, device offline, mDNS not resolving – try the IP |
| `incompatible_device` | firmware and integration come from different releases – update both |
| VIN empty / "ask the device again" does nothing | ignition off, ECU does not answer `09 02` (some cars don't) – type it from the registration document |
| "check digit does not match" | typo (most likely). Non-NA VINs only get a warning |
| Only the generic repo is offered | OBDb has no repository for that make/model, or the wrong make spelling – fix it in the confirm step, or use *Another repository…* |
| "rate limit" abort | GitHub's 60 requests/hour was hit; wait and retry (cached data is reused afterwards) |
| Delivery failed `E_FORBIDDEN_SERVICE` / `E_PID_INVALID` | should not happen with a matching integration/firmware; the message lists the offending field; file an issue with the diagnostics |
| Delivery failed `E_STORAGE` | flash write failed; old configuration is intact; retry; if it repeats reflash |
| Sensors "unavailable" | PID disabled on the device, vehicle asleep (values keep their last age in the attributes) or device offline |
| Entities missing after adding PIDs on the device | wait up to 30 s for the next poll |
