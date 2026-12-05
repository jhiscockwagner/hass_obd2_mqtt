# Project: ESPHome OBD-II Interface and Home Assistant Integration

You are an autonomous senior embedded systems engineer, ESPHome developer, and Home Assistant integration developer.

Your task is to design and implement a complete, production-quality project that provides OBD-II vehicle telemetry through a custom ESP32-based hardware device, with configuration and entity management through Home Assistant.

Do not stop at architectural recommendations or example code. Inspect the workspace, research the referenced projects, establish the architecture, and implement the project.

Work incrementally, validating each major subsystem before proceeding.

---

# 1. Project Objectives

Build two interconnected software components:

1. **ESPHome firmware**
   - Runs on a custom ESP32 board with an automotive OBD-II interface.
   - Implements the core functional capabilities of the WiCAN firmware project.
   - Uses ESPHome as its underlying firmware framework.
   - Communicates with vehicles through OBD-II.
   - Provides a local web interface for configuration and monitoring.
   - Stores PID configuration in non-volatile memory.
   - Publishes selected vehicle telemetry through MQTT.

2. **Home Assistant custom integration**
   - Discovers and communicates with the ESPHome device.
   - Identifies the vehicle using its VIN.
   - Retrieves vehicle-specific OBD-II PID definitions.
   - Allows users to select supported vehicle parameters.
   - Sends the selected PID configuration to the ESPHome device.
   - Provides appropriate Home Assistant entities and configuration management.

The two components must have a clearly defined communication contract and operate independently enough that the firmware remains functional without the Home Assistant integration.

---

# 2. Reference Projects and Research

Research the following projects before implementation:

### WiCAN firmware
https://github.com/meatpiHQ/wican-fw

Use this project as a functional reference for understanding:

- ESP32-based OBD-II communication.
- Supported automotive communication protocols.
- CAN bus communication.
- ISO-TP handling.
- ELM327-compatible command behavior, where applicable.
- OBD-II PID querying.
- MQTT telemetry publishing.
- Local device configuration.
- Web-based device management.
- Persistent configuration.

IMPORTANT:

The WiCAN project is a behavioral and architectural reference only.

Do not directly copy:
- Custom source code.
- Proprietary implementation details.
- Firmware binaries.
- Images or other project artifacts.
- Existing source files with superficial modifications.

Implement functionality independently using ESPHome, its public APIs, and appropriately licensed dependencies.

Study the project to understand expected functionality, not to reproduce its implementation.

### OBD PID database
https://github.com/obdb

Research the repository's:
- Data organization.
- Vehicle identification structure.
- Make/model/year compatibility.
- PID definitions.
- PID command formats.
- Supported diagnostic services.
- Units and conversion information.
- Vehicle-specific applicability.
- Repository update mechanism.

Do not assume that every PID in the repository is universally supported by every vehicle.

The integration must retrieve and interpret the actual repository data structure rather than relying on hardcoded examples.

### NHTSA VIN Decoder
https://vpic.nhtsa.dot.gov/decoder/

Use the NHTSA vPIC API to decode VIN information.

Determine the appropriate API endpoints and response structures.

The implementation must account for incomplete or ambiguous vehicle identification results.

---

# 3. Repository and Project Organization

First inspect the existing workspace.

Preserve existing useful files and infrastructure.

If starting from an empty workspace, create a logical project structure similar to:

```
project/
│
├── README.md
├── LICENSE
├── decisions.md
│
├── firmware/
│   ├── README.md
│   ├── esphome/
│   │   ├── obd2.yaml
│   │   └── secrets.yaml.example
│   │
│   ├── components/
│   │   └── obd2/
│   │       ├── __init__.py
│   │       ├── obd2.h
│   │       ├── obd2.cpp
│   │       └── ...
│   │
│   └── web/
│       └── ...
│
├── custom_components/
│   └── obd2_vehicle/
│       ├── __init__.py
│       ├── manifest.json
│       ├── config_flow.py
│       ├── const.py
│       ├── coordinator.py
│       ├── sensor.py
│       ├── diagnostics.py
│       ├── vehicle.py
│       ├── pid_database.py
│       └── ...
│
├── tests/
│   ├── firmware/
│   └── integration/
│
└── docs/
    ├── architecture.md
    ├── communication_protocol.md
    ├── hardware.md
    └── development.md
```

Adjust this organization as appropriate when actual implementation requirements become clear.

Do not create unnecessary abstractions or files merely to match this example.

---

# 4. Firmware Requirements

## 4.1 ESPHome-only implementation

The firmware must be built entirely using ESPHome.

Use:
- ESPHome YAML configuration.
- Native ESPHome components wherever possible.
- ESPHome external components for functionality not available natively.
- Custom ESPHome C++ components only when necessary.

Do not build a separate Arduino or PlatformIO firmware application.

The ESPHome project must compile using the normal ESPHome build process.

If custom components are required, document every relevant architectural decision in:

`decisions.md`

Each decision must include:

1. The problem being solved.
2. The native ESPHome functionality considered.
3. Alternative implementation approaches.
4. Why the selected implementation is preferable.
5. Important tradeoffs.
6. Any future migration considerations.

Do not use custom components simply because they are more convenient.

Prefer native ESPHome functionality whenever it can reasonably satisfy the requirement.

## 4.2 Static firmware distribution

The firmware must be a static image that the user can install through the ESPHome interface.

The Home Assistant integration must NOT:
- Upload firmware.
- Compile firmware.
- Modify ESPHome YAML.
- Change firmware build parameters.
- Provision device-specific firmware.
- Require a different firmware image for each vehicle.

The user will independently install the firmware through ESPHome.

The firmware should expose the required functionality through a stable configuration interface.

All vehicle-specific configuration must be delivered at runtime.

The firmware should remain usable without the custom Home Assistant integration.

## 4.3 Hardware abstraction

The custom ESP32 board contains an automotive OBD-II interface.

Do not assume a particular CAN transceiver, UART adapter, or hardware pinout without inspecting available hardware documentation.

Create a hardware abstraction layer so that the implementation can accommodate the actual board.

Identify all required hardware assumptions.

Document:
- ESP32 variant requirements.
- CAN controller requirements.
- CAN transceiver requirements.
- UART requirements, if applicable.
- OBD-II connector pin assignments.
- Power supply considerations.
- GPIO assignments.
- Automotive electrical protection requirements.

Do not hardcode unverified pin assignments.

If the hardware specifications are missing, create clearly marked configuration placeholders and document what must be confirmed.

## 4.4 OBD-II communication

Implement the necessary OBD-II communication functionality.

Prioritize:

- CAN-based OBD-II communication.
- ISO 15765-4.
- ISO-TP transport handling.
- Standard OBD-II diagnostic services.
- PID requests and responses.
- Response validation.
- Timeout handling.
- Communication error recovery.

Design the implementation so additional protocols can be supported later if practical.

Do not assume every vehicle uses the same communication protocol.

The device should support automatic protocol detection where feasible.

## 4.5 Device configuration and local web interface

The firmware must provide a local web interface.

The interface should allow users to:

- View device status.
- View OBD-II connection status.
- View detected vehicle information where available.
- View configured PIDs.
- Enable and disable individual PIDs.
- Review PID polling status.
- Review communication errors.
- Configure MQTT connectivity.
- View the last successful MQTT publication.
- Inspect diagnostic information.

The web interface is the primary user-facing mechanism for selecting which configured PIDs are actively polled and published.

Home Assistant should manage the available PID definitions and initial configuration, while the device retains control of its active selection.

The web interface must remain usable independently of Home Assistant.

## 4.6 Persistent configuration

The firmware must save its PID configuration to non-volatile memory.

Use an appropriate ESPHome-compatible persistence mechanism.

Requirements:

- Configuration survives power loss and reboot.
- Configuration survives temporary MQTT disconnection.
- Configuration can be updated remotely.
- Configuration can be changed through the device web interface.
- Configuration changes must be validated before saving.
- Avoid unnecessary flash writes.
- Handle interrupted or invalid configuration updates safely.

Consider versioning the stored configuration to support future schema changes.

---

# 5. Firmware Configuration API

Establish a documented communication interface between Home Assistant and ESPHome.

The integration must be able to send a complete vehicle/PID configuration to the device.

The device must acknowledge successful receipt and persistence.

The protocol should support:

- Device identification.
- Firmware version reporting.
- Configuration retrieval.
- Configuration updates.
- Configuration validation.
- Configuration acknowledgments.
- Active PID selection.
- Device status.
- Error reporting.

Evaluate appropriate communication mechanisms.

Potential approaches include:

- ESPHome native API.
- MQTT.
- HTTP REST endpoints.
- WebSocket.
- ESPHome services/actions.

Select an approach that is compatible with a static ESPHome firmware image and a native Home Assistant integration.

Avoid creating unnecessary dependencies on external brokers for initial configuration delivery.

The device should expose a stable API that does not depend on implementation details of the web interface.

Document the selected protocol in:

`docs/communication_protocol.md`

Include example requests, responses, data structures, error codes, and versioning rules.

---

# 6. Home Assistant Integration

Implement a native Home Assistant custom integration.

It should follow current Home Assistant development conventions.

The integration must be installable through HACS-compatible repository structure.

## 6.1 Configuration flow

The user should be able to add the integration through the Home Assistant UI.

The setup flow should:

1. Identify or request the ESPHome device.
2. Establish connectivity.
3. Request the vehicle VIN.
4. Validate the VIN format.
5. Decode the VIN using NHTSA.
6. Retrieve vehicle information.
7. Retrieve compatible PID definitions.
8. Present the identified vehicle for confirmation.
9. Allow manual correction.
10. Allow the user to complete setup.

Do not assume that VIN decoding always returns a sufficiently specific vehicle description.

## 6.2 VIN decoding and vehicle identification

Use the NHTSA vPIC API.

The vehicle identification process must be careful about overlapping vehicle classes and variants.

Examples:

- Toyota RAV4
- Toyota RAV4 Hybrid
- Toyota RAV4 Prime
- Ford F-150
- Ford F-150 Hybrid
- Chevrolet Silverado EV versus conventional Silverado

A generic model match must not automatically be treated as an exact match.

Build a vehicle identification model that retains as much information as possible:

- Manufacturer.
- Make.
- Model.
- Model year.
- Trim, when available.
- Engine configuration.
- Fuel type.
- Hybrid/electric classification.
- Drive configuration.
- Body class.
- Other relevant NHTSA attributes.

### Vehicle confirmation

After VIN decoding, show the user the decoded information.

Ask the user to confirm whether the identification is correct.

If the vehicle is ambiguous:
- Explain the ambiguity.
- Show the available matching variants.
- Request additional user input.

Allow the user to override any decoded fields through manual selection or input.

The manually confirmed vehicle identity must be stored separately from the raw NHTSA response.

This distinction is important because the confirmed vehicle identity determines which PID database entries are selected.

Do not silently select a generic vehicle match when a more specific variant is available.

## 6.3 Vehicle matching architecture

Create a dedicated vehicle matching module.

It should normalize vehicle names and attributes.

It should support:
- Exact matches.
- Case-insensitive matches.
- Manufacturer aliases.
- Model aliases.
- Hybrid/non-hybrid distinctions.
- EV variants.
- Trim distinctions where relevant.
- Year ranges.
- Engine-specific distinctions.

Implement a confidence or match-quality system.

A high-confidence exact match may be presented as the suggested selection.

A partial or ambiguous match must require user confirmation.

Do not use fuzzy string matching as the sole determinant of compatibility.

---

# 7. PID Database Integration

Use:

https://github.com/obdb

The integration should retrieve the relevant PID definitions from the repository.

First investigate the repository's actual schema and update strategy.

Do not invent a database schema before examining the source.

## 7.1 PID discovery

Given the confirmed vehicle identity, find the applicable PID definitions.

The matching process should consider:

- Make.
- Model.
- Year.
- Vehicle variant.
- Engine.
- Fuel type.
- Diagnostic protocol.
- PID applicability.
- Any repository-specific compatibility rules.

Do not assume that the database contains entries for every vehicle.

When no exact match exists:
- Explain the situation.
- Show broader compatible definitions where appropriate.
- Clearly identify uncertain matches.
- Allow manual selection if reasonable.

## 7.2 PID metadata

Preserve the information required to correctly interpret each PID.

Depending on the repository schema, this may include:

- PID identifier.
- Diagnostic service.
- Request bytes.
- Expected response.
- Response length.
- Units.
- Scaling.
- Offset.
- Signed/unsigned handling.
- Bitfield definitions.
- Value conversion.
- Description.
- Polling constraints.
- Vehicle applicability.

Do not assume every PID uses the standard OBD-II formula.

Some manufacturer-specific PIDs may require custom decoding logic.

The firmware must receive sufficient metadata to issue requests and interpret responses.

## 7.3 PID configuration delivery

Once the user confirms the vehicle and available PIDs, the integration should transmit the appropriate PID definitions to the ESPHome device.

The configuration should include:

- Schema version.
- Vehicle identification.
- Vehicle model year.
- PID definitions.
- PID request information.
- Response interpretation information.
- Default enabled/disabled state.
- Polling parameters where appropriate.

The device must validate the configuration.

It must acknowledge receipt and persistence.

If configuration delivery fails:
- Preserve the existing device configuration.
- Show a meaningful error.
- Allow retrying.
- Avoid partially applying an invalid configuration.

## 7.4 PID selection

The Home Assistant integration should expose the available PIDs for review.

However, the device's local web interface is the authoritative location for selecting which PIDs are actively polled and published.

The integration should be able to retrieve the device's active PID selection and reflect it appropriately in Home Assistant.

Do not create conflicting configuration authorities between Home Assistant and the device.

---

# 8. MQTT Telemetry

The firmware must publish selected PID values to MQTT.

Evaluate whether the device should:
- Publish directly to an independently configured MQTT broker.
- Use Home Assistant's MQTT broker.
- Support both.

The architecture should not require the Home Assistant integration to remain connected for normal telemetry operation.

Requirements:

- Configurable MQTT broker.
- Configurable credentials.
- Configurable topic prefix.
- Device identification.
- Structured telemetry payloads.
- Appropriate timestamps.
- Units and metadata.
- Connection status.
- Reconnection handling.
- Last Will and Testament where appropriate.
- Configurable publishing interval.

Use a predictable MQTT topic hierarchy.

For example:

```
obd2/<device_id>/availability
obd2/<device_id>/vehicle
obd2/<device_id>/telemetry
obd2/<device_id>/status
```

Telemetry payloads should use a consistent JSON structure.

Avoid publishing excessive data or overwhelming the vehicle's diagnostic network.

Provide configurable polling intervals and sensible defaults.

Implement scheduling so that different PIDs can have different polling intervals where supported.

---

# 9. Home Assistant Entities

Create appropriate entities for:

- Device connectivity.
- OBD-II connection status.
- Vehicle identification.
- VIN.
- Firmware version.
- MQTT status.
- Configured PID count.
- Active PID count.
- Individual active PID values.

Use appropriate device classes, units, state classes, and entity categories.

Dynamic PID entities should be created based on the configuration received from the device.

Avoid generating entities for every available PID.

Only create entities for configured/selected PIDs.

Ensure entity unique IDs remain stable across restarts and configuration updates.

The integration should use an appropriate coordinator architecture and avoid excessive polling.

---

# 10. Reliability and Safety

This device connects to an automotive diagnostic interface.

Design conservatively.

The firmware must be read-only with respect to vehicle control systems.

Do not implement:
- ECU coding.
- ECU programming.
- Diagnostic trouble code clearing.
- Actuator control.
- Vehicle configuration changes.
- Any operation that modifies vehicle state.

Only implement diagnostic read operations.

Pay particular attention to:
- CAN bus timeouts.
- Malformed responses.
- Unexpected ECU responses.
- Bus-off recovery.
- Network disconnection.
- MQTT outages.
- Invalid PID definitions.
- Configuration corruption.
- Flash write endurance.
- Watchdog behavior.
- ESP32 memory constraints.

Ensure polling does not create excessive bus traffic.

Do not assume all ECUs support simultaneous or rapid PID requests.

---

# 11. Testing Requirements

Create automated tests wherever practical.

## Home Assistant tests

Test:

- VIN validation.
- NHTSA API response parsing.
- Incomplete VIN decoder responses.
- Vehicle matching.
- Hybrid/non-hybrid disambiguation.
- Manual overrides.
- PID repository parsing.
- Vehicle/PID compatibility.
- Configuration serialization.
- Device configuration delivery.
- Configuration failure recovery.
- Dynamic entity creation.
- Entity unique ID stability.

Use mocked HTTP responses.

Tests must not require live NHTSA or GitHub access.

## Firmware tests

Test:

- PID request serialization.
- Response parsing.
- PID scaling.
- Signed and unsigned values.
- Invalid responses.
- Configuration validation.
- Persistent configuration.
- Configuration version migration.
- MQTT payload serialization.

Where hardware is required, provide a clear hardware-in-the-loop test plan.

## Build validation

At minimum:

- Validate ESPHome YAML.
- Compile the ESPHome firmware.
- Run Python linting.
- Run Python type checking where practical.
- Run Home Assistant integration tests.
- Validate the integration manifest.
- Validate HACS compatibility.

Do not claim a test passed unless it was actually executed.

---

# 12. Documentation

Create complete documentation.

## README.md

Explain:
- Project purpose.
- Features.
- Architecture.
- Hardware requirements.
- Installation.
- Configuration.
- Limitations.

## Firmware README

Explain:
- Supported ESP32 hardware.
- Required peripherals.
- ESPHome installation.
- Firmware compilation.
- Flashing through ESPHome.
- Web interface access.
- MQTT configuration.

Make it clear that the user installs the static firmware image through ESPHome.

## Home Assistant installation

Explain:
- HACS installation.
- Manual installation.
- Integration setup.
- VIN entry.
- Vehicle confirmation.
- Manual vehicle override.
- PID selection.
- Device configuration delivery.
- Troubleshooting.

## Hardware documentation

Document:
- Required components.
- Pin assignments.
- OBD-II connections.
- Electrical requirements.
- Automotive protection considerations.

Clearly distinguish verified information from assumptions.

---

# 13. Architectural Decision Log

Create and maintain:

`decisions.md`

This file is mandatory.

Every significant architectural decision involving custom ESPHome functionality must be documented.

Include decisions about:

- Native ESPHome versus custom components.
- OBD-II communication implementation.
- CAN bus handling.
- ISO-TP implementation.
- Device configuration transport.
- Persistent configuration storage.
- Local web interface implementation.
- MQTT publishing.
- Dynamic PID configuration.

For each decision, document:

1. Context.
2. Problem.
3. Alternatives considered.
4. Advantages and disadvantages of each alternative.
5. Selected approach.
6. Justification.
7. Consequences and limitations.

If new information invalidates a previous decision, update the decision log rather than silently changing the implementation.

---

# 14. Development Workflow

Follow this implementation sequence.

### Phase 1: Research and architecture

1. Inspect the workspace.
2. Inspect the WiCAN firmware repository.
3. Inspect the OBDb repository.
4. Inspect NHTSA vPIC API documentation.
5. Identify hardware assumptions.
6. Determine ESPHome native capabilities.
7. Identify where custom components are unavoidable.
8. Define the firmware/integration communication contract.
9. Create the architecture documentation.
10. Create the initial decisions.md.

Do not begin substantial implementation until the architecture and major technical constraints are understood.

### Phase 2: Firmware foundation

1. Create the ESPHome project.
2. Establish hardware abstraction.
3. Implement OBD-II communication.
4. Implement PID request/response handling.
5. Implement configuration persistence.
6. Implement the configuration API.
7. Implement MQTT telemetry.
8. Implement the local web interface.
9. Validate compilation.

### Phase 3: Home Assistant integration

1. Create the custom integration.
2. Implement VIN validation.
3. Implement NHTSA decoding.
4. Implement vehicle matching.
5. Implement user confirmation and overrides.
6. Implement OBDb retrieval.
7. Implement PID matching.
8. Implement device configuration delivery.
9. Implement dynamic entities.
10. Implement diagnostics.

### Phase 4: Integration and testing

1. Validate communication between firmware and integration.
2. Test configuration updates.
3. Test persistent storage.
4. Test MQTT telemetry.
5. Test vehicle matching edge cases.
6. Test error recovery.
7. Run automated tests.
8. Validate the complete build.

### Phase 5: Documentation and release readiness

1. Complete installation documentation.
2. Document hardware requirements.
3. Document known limitations.
4. Document supported protocols.
5. Document firmware flashing.
6. Document integration installation.
7. Provide a final implementation summary.

---

# 15. Important Development Rules

These requirements are mandatory.

1. Do not copy proprietary or custom source code from WiCAN.
2. Do not build firmware outside ESPHome.
3. Do not create vehicle-specific firmware images.
4. Do not make Home Assistant responsible for firmware compilation or flashing.
5. Do not make the integration dependent on modifying ESPHome YAML.
6. Do not hardcode vehicle-specific PID definitions.
7. Do not assume VIN decoding provides exact vehicle identification.
8. Do not conflate hybrid and non-hybrid models.
9. Do not silently accept ambiguous vehicle matches.
10. Do not overwrite working device configuration when a new configuration fails validation.
11. Do not create unnecessary custom ESPHome components.
12. Document custom component decisions in decisions.md.
13. Prefer maintainable, well-tested implementations over shortcuts.
14. Do not claim functionality is implemented when only a placeholder exists.
15. Clearly document incomplete functionality and hardware dependencies.
16. Do not fabricate successful build or test results.

Use current stable ESPHome and Home Assistant APIs. Verify API compatibility rather than relying on outdated examples.

---

# 16. Final Deliverables

At completion, provide:

1. Complete ESPHome firmware source.
2. Static ESPHome firmware build configuration.
3. Any required custom ESPHome components.
4. Complete Home Assistant custom integration.
5. PID database integration.
6. NHTSA VIN decoding functionality.
7. Vehicle matching and manual override functionality.
8. Device configuration communication protocol.
9. MQTT telemetry implementation.
10. Local device web interface.
11. Automated tests.
12. README.md.
13. decisions.md.
14. Architecture and protocol documentation.
15. Hardware documentation.
16. Installation instructions.

Conclude with an implementation report containing:

- Features implemented.
- Architecture decisions.
- Custom ESPHome components created.
- Build results.
- Test results.
- Known limitations.
- Hardware assumptions requiring confirmation.
- Remaining work.

---

# 17. Execution Instructions

Operate autonomously within the Nimbalyst workspace.

Use available repository, terminal, and file-editing capabilities.

Research the referenced repositories and documentation before making implementation decisions.

Do not ask for confirmation on routine implementation details.

When a decision involves an unknown hardware specification, do not invent an answer. Use a documented placeholder and continue implementing independent portions of the project.

Prioritize a working, testable vertical slice over creating large amounts of untested code.

A successful initial vertical slice should demonstrate:

1. ESPHome firmware compiling.
2. Device establishing OBD-II communication.
3. A known PID being requested and decoded.
4. A configuration being delivered from Home Assistant.
5. Configuration being persisted across reboot.
6. The device publishing the selected PID through MQTT.
7. Home Assistant receiving and exposing the telemetry.

Once that vertical slice works, expand functionality toward the full requirements.

The final objective is a maintainable, independently implemented ESPHome-based automotive telemetry platform with a native Home Assistant integration.
