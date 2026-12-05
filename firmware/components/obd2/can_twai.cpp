#include "can_twai.h"

#ifdef OBD2_CAN_TWAI

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::obd2 {

static const char *const TAG = "obd2.can";

bool CanBackendTwai::start(uint32_t bitrate, bool listen_only) {
  if (this->node_ != nullptr) this->stop();
  twai_onchip_node_config_t cfg = {};
  cfg.io_cfg.tx = static_cast<gpio_num_t>(this->tx_pin_);
  cfg.io_cfg.rx = static_cast<gpio_num_t>(this->rx_pin_);
  cfg.io_cfg.quanta_clk_out = static_cast<gpio_num_t>(-1);
  cfg.io_cfg.bus_off_indicator = static_cast<gpio_num_t>(-1);
  cfg.bit_timing.bitrate = bitrate;
  cfg.fail_retry_cnt = 3;  // bounded hardware retries: never hammer a silent bus
  cfg.tx_queue_depth = static_cast<uint32_t>(this->tx_depth_);
  cfg.intr_priority = 0;
  cfg.flags.enable_listen_only = listen_only ? 1 : 0;

  esp_err_t err = twai_new_node_onchip(&cfg, &this->node_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "twai_new_node_onchip failed: %s", esp_err_to_name(err));
    this->node_ = nullptr;
    return false;
  }
  twai_event_callbacks_t cbs = {};
  cbs.on_rx_done = &CanBackendTwai::on_rx_done_;
  cbs.on_state_change = &CanBackendTwai::on_state_;
  cbs.on_error = &CanBackendTwai::on_error_;
  err = twai_node_register_event_callbacks(this->node_, &cbs, this);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "register callbacks failed: %s", esp_err_to_name(err));
    twai_node_delete(this->node_);
    this->node_ = nullptr;
    return false;
  }
  // Accept every frame (one filter for 11-bit, one for 29-bit identifiers); we filter in software.
  twai_mask_filter_config_t f_std = {};
  f_std.id = 0;
  f_std.mask = 0;
  f_std.is_ext = 0;
  twai_mask_filter_config_t f_ext = f_std;
  f_ext.is_ext = 1;
  if (twai_node_config_mask_filter(this->node_, 0, &f_std) != ESP_OK ||
      twai_node_config_mask_filter(this->node_, 1, &f_ext) != ESP_OK) {
    ESP_LOGW(TAG, "could not configure accept-all filters; relying on driver defaults");
  }
  this->head_.store(0);
  this->tail_.store(0);
  this->listen_only_ = listen_only;
  err = twai_node_enable(this->node_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "twai_node_enable failed: %s", esp_err_to_name(err));
    twai_node_delete(this->node_);
    this->node_ = nullptr;
    return false;
  }
  this->state_.store(static_cast<int>(TWAI_ERROR_ACTIVE));
  ESP_LOGI(TAG, "CAN started: %u bit/s%s", static_cast<unsigned>(bitrate), listen_only ? " (listen-only)" : "");
  return true;
}

void CanBackendTwai::stop() {
  if (this->node_ == nullptr) return;
  twai_node_disable(this->node_);
  twai_node_delete(this->node_);
  this->node_ = nullptr;
  this->state_.store(static_cast<int>(TWAI_ERROR_BUS_OFF));
}

bool CanBackendTwai::send(uint32_t id, bool ext, const uint8_t *data, uint8_t len) {
  if (this->node_ == nullptr || this->listen_only_ || len > 8) return false;
  // The driver keeps a pointer to the frame until it is sent: use a small rotating pool.
  TxSlot &s = this->tx_pool_[this->tx_next_++ % kTxPool];
  memset(&s.frame, 0, sizeof(s.frame));
  memcpy(s.data, data, len);
  s.frame.header.id = id;
  s.frame.header.dlc = len;
  s.frame.header.ide = ext ? 1 : 0;
  s.frame.buffer = s.data;
  s.frame.buffer_len = len;
  esp_err_t err = twai_node_transmit(this->node_, &s.frame, 0);
  if (err != ESP_OK) {
    this->tx_failed_++;
    return false;
  }
  return true;
}

bool CanBackendTwai::receive(CanRx &out) {
  uint32_t t = this->tail_.load(std::memory_order_relaxed);
  if (t == this->head_.load(std::memory_order_acquire)) return false;
  out = this->ring_[t % kRxRing];
  this->tail_.store(t + 1, std::memory_order_release);
  return true;
}

CanHealth CanBackendTwai::health() {
  CanHealth h;
  h.rx_dropped = this->dropped_.load();
  h.bus_errors = this->bus_errors_.load();
  h.tx_failed = this->tx_failed_;
  if (this->node_ == nullptr) return h;
  twai_node_status_t st = {};
  twai_node_record_t rec = {};
  if (twai_node_get_info(this->node_, &st, &rec) == ESP_OK) {
    h.tec = st.tx_error_count;
    h.rec = st.rx_error_count;
    switch (st.state) {
      case TWAI_ERROR_ACTIVE: h.state = "active"; break;
      case TWAI_ERROR_WARNING: h.state = "warning"; break;
      case TWAI_ERROR_PASSIVE: h.state = "passive"; break;
      default: h.state = "bus_off"; break;
    }
  }
  return h;
}

void CanBackendTwai::service() {
  if (this->node_ == nullptr) return;
  if (this->state_.load() == static_cast<int>(TWAI_ERROR_BUS_OFF)) {
    uint32_t now = millis();
    if (now - this->last_recover_ms_ > 1000) {  // rate-limited bus-off recovery
      this->last_recover_ms_ = now;
      esp_err_t err = twai_node_recover(this->node_);
      if (err == ESP_OK) ESP_LOGW(TAG, "bus-off: recovery started");
    }
  }
}

// ---- ISR callbacks --------------------------------------------------------------------------
bool IRAM_ATTR CanBackendTwai::on_rx_done_(twai_node_handle_t h, const twai_rx_done_event_data_t *, void *ctx) {
  auto *self = static_cast<CanBackendTwai *>(ctx);
  uint8_t buf[8];
  twai_frame_t f = {};
  f.buffer = buf;
  f.buffer_len = sizeof(buf);
  if (twai_node_receive_from_isr(h, &f) != ESP_OK) return false;
  if (f.header.rtr || f.header.fdf) return false;  // only classic data frames matter for OBD
  uint32_t head = self->head_.load(std::memory_order_relaxed);
  if (head - self->tail_.load(std::memory_order_acquire) >= kRxRing) {
    self->dropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  CanRx &r = self->ring_[head % kRxRing];
  r.id = f.header.id;
  r.ext = f.header.ide;
  uint8_t n = f.header.dlc > 8 ? 8 : static_cast<uint8_t>(f.header.dlc);
  r.len = n;
  for (uint8_t i = 0; i < n; i++) r.data[i] = buf[i];
  self->head_.store(head + 1, std::memory_order_release);
  return false;
}

bool IRAM_ATTR CanBackendTwai::on_state_(twai_node_handle_t, const twai_state_change_event_data_t *e, void *ctx) {
  static_cast<CanBackendTwai *>(ctx)->state_.store(static_cast<int>(e->new_sta), std::memory_order_relaxed);
  return false;
}

bool IRAM_ATTR CanBackendTwai::on_error_(twai_node_handle_t, const twai_error_event_data_t *, void *ctx) {
  static_cast<CanBackendTwai *>(ctx)->bus_errors_.fetch_add(1, std::memory_order_relaxed);
  return false;
}

}  // namespace esphome::obd2

#endif  // OBD2_CAN_TWAI
