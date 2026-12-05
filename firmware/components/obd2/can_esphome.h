#pragma once

#include "esphome/core/defines.h"

#ifdef OBD2_CAN_ESPHOME

#include <deque>

#include "can_backend.h"
#include "esphome/components/canbus/canbus.h"

namespace esphome::obd2 {

// Adapter for any ESPHome `canbus` platform (fixed bit rate, no listen-only).
class CanBackendEsphome final : public CanBackend {
 public:
  explicit CanBackendEsphome(canbus::Canbus *bus) : bus_(bus) {
    bus_->add_callback([this](uint32_t id, bool ext, bool rtr, const std::vector<uint8_t> &d) {
      if (rtr || d.size() > 8) return;
      if (this->q_.size() >= 64) {
        this->dropped_++;
        this->q_.pop_front();
      }
      CanRx r;
      r.id = id;
      r.ext = ext;
      r.len = static_cast<uint8_t>(d.size());
      for (size_t i = 0; i < d.size(); i++) r.data[i] = d[i];
      this->q_.push_back(r);
    });
  }
  const char *name() const override { return "esphome canbus"; }
  bool start(uint32_t, bool) override { this->started_ = true; return true; }
  void stop() override { this->started_ = false; }
  bool send(uint32_t id, bool ext, const uint8_t *d, uint8_t len) override {
    if (!this->started_) return false;
    bool ok = this->bus_->send_data(id, ext, false, d, len) == canbus::ERROR_OK;
    if (!ok) this->tx_failed_++;
    return ok;
  }
  bool receive(CanRx &out) override {
    if (this->q_.empty()) return false;
    out = this->q_.front();
    this->q_.pop_front();
    return true;
  }
  CanHealth health() override {
    CanHealth h;
    auto st = this->bus_->get_status();
    h.state = st.bus_off ? "bus_off" : "active";
    h.tec = st.tx_error_counter;
    h.rec = st.rx_error_counter;
    h.rx_dropped = this->dropped_;
    h.tx_failed = this->tx_failed_;
    return h;
  }
  void service() override {}
  bool runtime_bitrate() const override { return false; }
  bool supports_listen_only() const override { return false; }

 protected:
  canbus::Canbus *bus_;
  std::deque<CanRx> q_;
  uint32_t dropped_{0}, tx_failed_{0};
  bool started_{false};
};

}  // namespace esphome::obd2

#endif  // OBD2_CAN_ESPHOME
