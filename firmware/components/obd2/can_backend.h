// Hardware abstraction for the CAN controller.
//
// Two implementations exist:
//   * CanBackendTwai    - ESP-IDF "esp_driver_twai" on-chip controller (required on ESP32-C5 because
//                         ESPHome's esp32_can uses the legacy driver, which is not built for
//                         TWAI-FD capable chips).  Supports run-time bit-rate selection and
//                         listen-only mode (used for bit-rate detection).
//   * CanBackendEsphome - adapter around any ESPHome `canbus` component (esp32_can on other chips,
//                         mcp2515, ...).  Bit rate is fixed at compile time.
#pragma once

#include <cstdint>
#include <cstring>

namespace esphome::obd2 {

struct CanRx {
  uint32_t id = 0;
  bool ext = false;
  uint8_t len = 0;
  uint8_t data[8] = {0};
};

struct CanHealth {
  const char *state = "stopped";  // stopped | active | warning | passive | bus_off
  uint32_t tec = 0, rec = 0;
  uint32_t bus_errors = 0;
  uint32_t rx_dropped = 0;
  uint32_t tx_failed = 0;
};

class CanBackend {
 public:
  virtual ~CanBackend() = default;
  virtual const char *name() const = 0;
  // (Re)start the controller.  `bitrate` is ignored by backends without run-time bit-rate support.
  virtual bool start(uint32_t bitrate, bool listen_only) = 0;
  virtual void stop() = 0;
  virtual bool send(uint32_t id, bool ext, const uint8_t *data, uint8_t len) = 0;
  // Non-blocking; returns false when no frame is pending.  Call from the main loop only.
  virtual bool receive(CanRx &out) = 0;
  virtual CanHealth health() = 0;
  // Called periodically from the main loop; performs bus-off recovery.
  virtual void service() = 0;
  virtual bool runtime_bitrate() const = 0;
  virtual bool supports_listen_only() const = 0;
};

}  // namespace esphome::obd2
