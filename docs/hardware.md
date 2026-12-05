# Hardware

Everything here is classified as **Verified** (read from the vendor README / schematic text in this
workspace, or from a datasheet), **Derived** (computed from verified values) or **To confirm**
(not determinable from the documents; nothing is invented – the firmware uses a placeholder or
leaves the feature off). *Nothing in this project has been run on the physical board.*

## Target board

WeAct Studio *CANFD Dev Board V1 (ESP32-C5)* with an OBD-II (J1962) plug – vendor files in
`WeActStudio.CANFDDevBoardV1_ESP32C5/`.

| Item | Status | Source / note |
| --- | --- | --- |
| Module ESP32-C5-WROOM-1 | Verified | vendor README, module datasheet in `Doc/` |
| ESP32 variant required: **ESP32-C5** (ESP-IDF framework) | Verified | ESPHome `esp32: variant: esp32c5`; compiled (`.build-scratch/compile_c5.log`) |
| CAN controller: on-chip TWAI (TWAI-FD capable) | Verified | ESP-IDF `SOC_TWAI_SUPPORT_FD=1` for C5; used in classic-CAN mode |
| Flash size | **To confirm** | module is sold as N4 (4 MB) / N8R8 (8 MB); firmware needs 1.17 MB per OTA slot and fits the default 4 MB layout (66.6 % of the 1.75 MB slot) |
| UART/K-Line interface | none | board has no K-Line transceiver; ISO 9141 / KWP2000 / J1850 are **not supported** |

## Pin assignment

| Function | GPIO / pin | Status |
| --- | --- | --- |
| CAN TX → transceiver TXD | GPIO23 | Verified (README); schematic names the net `CAN_TXD` |
| CAN RX ← transceiver RXD | GPIO24 | Verified (README); schematic names the net `CAN_RXD` |
| OBD-II pin 6 (CAN-H) / pin 14 (CAN-L) | – | Verified (README) |
| OBD-II pin 16 (battery +) / pins 4, 5 (ground) | – | Verified (README) |
| Vehicle supply sense | GPIO1, divider 51 kΩ / 510 kΩ / 51 kΩ, `V = mV × (51+510+51)/51 = mV × 12` | Verified (README formula) – used for the "Vehicle supply voltage" sensor; ADC accuracy/attenuation **To confirm** |
| WS2812 RGB LED | GPIO27 | Verified (README); *not used by the firmware* |
| User key | GPIO28 | Verified (README); ESPHome warns GPIO28 is a **strapping pin** – the key is read as an input only |
| Transceiver standby (STB) | **To confirm** | the schematic shows an STB pin on the SIT1051ATK/3 but the text extraction does not reveal what it is connected to. **No GPIO is assumed**; see the `TODO(verify)` block in `firmware/esphome/boards/weact_esp32c5_canfd.yaml` |
| 18-pin FPC (GPIO0-12, 25, 26, 3V3, 5 V, GND) | Verified (README) | unused |

All of this lives in one file, `boards/weact_esp32c5_canfd.yaml`; the component itself has no board
knowledge (`can_tx_pin`, `can_rx_pin`).

## CAN transceiver and bus

- Transceiver **SIT1051ATK/3** (TJA1051-class high-speed CAN transceiver): Verified from the
  schematic (pins TXD, RXD, STB, CANH, CANL, VIO, VCC, GND). Supply/logic-level (VIO) wiring to the
  3.3 V ESP32 side: **To confirm**.
- Bit rates: ISO 15765-4 uses 500 kbit/s (most cars since ~2008) or 250 kbit/s. The firmware scans
  both (`candidate_bitrates`, listen-only first) and remembers the last good rate. 125 k/1 M can be
  added to the list; K-Line and J1850 are out of scope.
- Addressing: 11-bit (functional `7DF`, physical `7E0–7E7` ↔ `7E8–7EF`) and 29-bit
  (`18DB33F1`, `18DAxxF1`) are supported.
- Listen-only mode is used during bit-rate detection, so the device does not transmit (or ACK) at a
  wrong rate while scanning; active probing is only used if nothing was heard at all.

## Power

- OBD-II pin 16 is **permanent battery positive** (12 V cars; trucks may be 24 V).
  Verified protection on the schematic: **SMBJ36A TVS** on VBUS, **LGS5145** buck converter to 5 V,
  **PESD2CANFD24V** ESD diode on the CAN lines. 
- The board is powered whenever it is plugged in. An ESP32 with Wi-Fi draws on the order of tens to
  100 mA, which can **flatten a car battery over days**. Unplug when parked, or add a switched
  supply. Deep-sleep on ignition-off is **not implemented** (idea: wake on CAN activity).
- Because the device is permanently connected, the firmware is deliberately quiet: it backs off to
  one probe every ≤30 s when the vehicle is asleep and never transmits unsolicited data.

## Electrical/automotive protection checklist (design requirements)

| Requirement | Board status |
| --- | --- |
| Reverse-/over-voltage on VBUS | TVS (SMBJ36A) present |
| Transient/ESD on CAN-H/L | PESD2CANFD24V present (Verified) |
| Common-mode choke on CAN | **Confirmed** |
| Fused supply | Confirmed |
| Bus load / termination | see above |
| Read-only behaviour | enforced in firmware, not by hardware |
