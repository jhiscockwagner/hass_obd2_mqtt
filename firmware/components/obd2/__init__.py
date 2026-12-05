"""ESPHome external component: OBD-II over CAN (ISO 15765-4 / ISO-TP) with runtime PID configuration.

See docs/architecture.md and decisions.md for why a custom component is required.
"""

import base64
import gzip
from pathlib import Path

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import pins
from esphome.components import canbus, mqtt, web_server_base
from esphome.components.esp32 import include_builtin_idf_component
from esphome.components.web_server_base import CONF_WEB_SERVER_BASE_ID
from esphome.const import CONF_ID, CONF_PASSWORD, CONF_USERNAME

CODEOWNERS = []
DEPENDENCIES = ["network", "esp32"]
AUTO_LOAD = ["web_server_base"]

FIRMWARE_VERSION = "1.0.0"

CONF_CANBUS_ID = "canbus_id"
CONF_CAN_TX_PIN = "can_tx_pin"
CONF_CAN_RX_PIN = "can_rx_pin"
CONF_BITRATE = "bitrate"
CONF_CANDIDATE_BITRATES = "candidate_bitrates"
CONF_MQTT_ID = "mqtt_id"
CONF_TIME_ID = "time_id"
CONF_AUTH = "auth"
CONF_BOARD = "board"

obd2_ns = cg.esphome_ns.namespace("obd2")
OBD2Component = obd2_ns.class_("OBD2Component", cg.Component)

VALID_BITRATES = (125000, 250000, 500000, 1000000)


def _bitrate(value):
    if isinstance(value, str) and value.lower() == "auto":
        return 0
    value = cv.positive_int(value)
    if value not in VALID_BITRATES:
        raise cv.Invalid(f"bitrate must be 'auto' or one of {VALID_BITRATES}")
    return value


def _validate(config):
    use_esphome_can = CONF_CANBUS_ID in config
    use_twai = CONF_CAN_TX_PIN in config or CONF_CAN_RX_PIN in config
    if use_esphome_can and use_twai:
        raise cv.Invalid(
            f"use either '{CONF_CANBUS_ID}' (ESPHome canbus component) or "
            f"'{CONF_CAN_TX_PIN}'/'{CONF_CAN_RX_PIN}' (on-chip TWAI), not both"
        )
    if not use_esphome_can and not (CONF_CAN_TX_PIN in config and CONF_CAN_RX_PIN in config):
        raise cv.Invalid(f"set '{CONF_CAN_TX_PIN}' and '{CONF_CAN_RX_PIN}' (on-chip TWAI) or '{CONF_CANBUS_ID}'")
    if use_esphome_can and config[CONF_BITRATE] == 0:
        # An ESPHome canbus component has a compile-time bit rate: nothing to detect.
        config[CONF_BITRATE] = 500000
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(OBD2Component),
            cv.GenerateID(CONF_WEB_SERVER_BASE_ID): cv.use_id(web_server_base.WebServerBase),
            cv.Optional(CONF_CANBUS_ID): cv.use_id(canbus.CanbusComponent),
            cv.Optional(CONF_CAN_TX_PIN): pins.internal_gpio_output_pin_number,
            cv.Optional(CONF_CAN_RX_PIN): pins.internal_gpio_input_pin_number,
            cv.Optional(CONF_BITRATE, default="auto"): _bitrate,
            cv.Optional(CONF_CANDIDATE_BITRATES, default=[500000, 250000]): cv.ensure_list(
                cv.one_of(*VALID_BITRATES, int=True)
            ),
            cv.Optional(CONF_MQTT_ID): cv.use_id(mqtt.MQTTClientComponent),
            cv.Optional(CONF_TIME_ID): cv.use_id(cg.esphome_ns.namespace("time").class_("RealTimeClock")),
            cv.Optional(CONF_AUTH): cv.Schema(
                {
                    cv.Required(CONF_USERNAME): cv.string_strict,
                    cv.Required(CONF_PASSWORD): cv.string_strict,
                }
            ),
            cv.Optional(CONF_BOARD, default="generic"): cv.string,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
    _validate,
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    base = await cg.get_variable(config[CONF_WEB_SERVER_BASE_ID])
    cg.add(var.set_web_server_base(base))
    cg.add(var.set_fw_version(FIRMWARE_VERSION))
    cg.add(var.set_board(config[CONF_BOARD]))
    cg.add(var.set_bitrate(config[CONF_BITRATE]))
    for b in config[CONF_CANDIDATE_BITRATES]:
        cg.add(var.add_candidate_bitrate(b))

    if CONF_CANBUS_ID in config:
        cg.add_define("OBD2_CAN_ESPHOME")
        bus = await cg.get_variable(config[CONF_CANBUS_ID])
        cg.add(var.set_canbus(bus))
    else:
        # ESP-IDF's new on-chip TWAI driver (works on TWAI-FD capable chips such as the ESP32-C5).
        cg.add_define("OBD2_CAN_TWAI")
        include_builtin_idf_component("esp_driver_twai")
        cg.add(var.set_twai_pins(config[CONF_CAN_TX_PIN], config[CONF_CAN_RX_PIN]))

    if CONF_MQTT_ID in config:
        m = await cg.get_variable(config[CONF_MQTT_ID])
        cg.add(var.set_mqtt(m))
    if CONF_TIME_ID in config:
        cg.add_define("OBD2_USE_TIME")
        t = await cg.get_variable(config[CONF_TIME_ID])
        cg.add(var.set_time(t))

    if CONF_AUTH in config:
        raw = f"{config[CONF_AUTH][CONF_USERNAME]}:{config[CONF_AUTH][CONF_PASSWORD]}"
        token = base64.b64encode(raw.encode()).decode()
        cg.add(var.set_basic_auth(f"Basic {token}"))

    # Embed the single-page web UI (gzip-compressed) into flash.
    html = (Path(__file__).parent / "web" / "index.html").read_bytes()
    gz = gzip.compress(html, 9, mtime=0)
    arr = ",".join(str(b) for b in gz)
    cg.add_global(cg.RawStatement(f"static const uint8_t OBD2_UI_GZ[] PROGMEM = {{{arr}}};"))
    cg.add(var.set_ui(cg.RawExpression("OBD2_UI_GZ"), len(gz)))
