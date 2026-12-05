#pragma once

#include "esphome/core/defines.h"

#ifdef OBD2_CAN_TWAI

#include <atomic>

#include "can_backend.h"
#include "esp_twai.h"
#include "esp_twai_onchip.h"

namespace esphome::obd2 {

class CanBackendTwai final : public CanBackend {
 public:
  CanBackendTwai(int tx_pin, int rx_pin, int tx_queue_depth = 8) : tx_pin_(tx_pin), rx_pin_(rx_pin), tx_depth_(tx_queue_depth) {}
  const char *name() const override { return "esp-idf twai (on-chip)"; }
  bool start(uint32_t bitrate, bool listen_only) override;
  void stop() override;
  bool send(uint32_t id, bool ext, const uint8_t *data, uint8_t len) override;
  bool receive(CanRx &out) override;
  CanHealth health() override;
  void service() override;
  bool runtime_bitrate() const override { return true; }
  bool supports_listen_only() const override { return true; }

 protected:
  static constexpr uint32_t kRxRing = 64;   // power of two
  static constexpr uint32_t kTxPool = 8;
  struct TxSlot {
    twai_frame_t frame;
    uint8_t data[8];
  };

  static bool on_rx_done_(twai_node_handle_t h, const twai_rx_done_event_data_t *e, void *ctx);
  static bool on_state_(twai_node_handle_t h, const twai_state_change_event_data_t *e, void *ctx);
  static bool on_error_(twai_node_handle_t h, const twai_error_event_data_t *e, void *ctx);

  int tx_pin_, rx_pin_;
  int tx_depth_;
  twai_node_handle_t node_{nullptr};
  bool listen_only_{false};
  std::atomic<uint32_t> head_{0}, tail_{0};   // SPSC ring: ISR produces, main loop consumes
  CanRx ring_[kRxRing];
  std::atomic<uint32_t> dropped_{0};
  std::atomic<uint32_t> bus_errors_{0};
  std::atomic<int> state_{static_cast<int>(TWAI_ERROR_BUS_OFF)};
  uint32_t tx_failed_{0};
  uint32_t tx_next_{0};
  TxSlot tx_pool_[kTxPool];
  uint32_t last_recover_ms_{0};
};

}  // namespace esphome::obd2

#endif  // OBD2_CAN_TWAI
