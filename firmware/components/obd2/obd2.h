#pragma once

#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "esphome/core/preferences.h"

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "can_backend.h"
#include "core_device_model.h"

#ifdef USE_MQTT
#include "esphome/components/mqtt/mqtt_client.h"
#endif
#ifdef OBD2_USE_TIME
#include "esphome/components/time/real_time_clock.h"
#endif
#ifdef OBD2_CAN_ESPHOME
#include "esphome/components/canbus/canbus.h"
#endif

namespace esphome::web_server_base {
class WebServerBase;
}

namespace esphome::obd2 {

class OBD2WebHandler;

// A unit of work posted by the HTTP task and executed on the main loop (single-threaded model).
struct Job {
  std::string method, path, query, body;
  obd2core::ApiResult result;
  std::atomic<bool> done{false};
  std::atomic<bool> cancelled{false};
};

// obd2core::BlobIO on top of ESPHome preferences (NVS on ESP32), one preference per chunk.
class PrefBlobIO final : public obd2core::BlobIO {
 public:
  bool read(uint32_t index, uint8_t *buf) override;
  bool write(uint32_t index, const uint8_t *buf) override;

 protected:
  ESPPreferenceObject &pref_(uint32_t index);
  std::map<uint32_t, ESPPreferenceObject> prefs_;
};

class OBD2Component : public Component {
 public:
  // ---- configuration (called from generated code) ----
  void set_web_server_base(web_server_base::WebServerBase *b) { this->web_base_ = b; }
  void set_fw_version(const char *v) { this->fw_version_ = v; }
  void set_board(const char *b) { this->board_ = b; }
  void set_basic_auth(const char *header_value) { this->auth_header_ = header_value; }
  void set_ui(const uint8_t *data, size_t len) { this->ui_data_ = data; this->ui_len_ = len; }
  void set_bitrate(uint32_t b) { this->fixed_bitrate_ = b; }  // 0 = auto-detect
  void add_candidate_bitrate(uint32_t b) { this->bitrates_.push_back(b); }
#ifdef OBD2_CAN_TWAI
  void set_twai_pins(int tx, int rx) { this->tx_pin_ = tx; this->rx_pin_ = rx; }
#endif
#ifdef OBD2_CAN_ESPHOME
  void set_canbus(canbus::Canbus *c) { this->canbus_ = c; }
#endif
#ifdef USE_MQTT
  void set_mqtt(mqtt::MQTTClientComponent *m) { this->mqtt_ = m; }
#endif
#ifdef OBD2_USE_TIME
  void set_time(time::RealTimeClock *t) { this->time_ = t; }
#endif

  // ---- Component ----
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  // ---- accessors for YAML lambdas (native ESPHome entities) ----
  std::string vin() const;
  std::string vehicle_text() const;
  std::string fw_version() const { return this->fw_version_; }
  bool obd_connected() const;
  size_t configured_pid_count() const;
  size_t enabled_pid_count() const;
  std::string mqtt_state_text() const;
  std::string can_state_text() const;

  // ---- used by the HTTP handler ----
  const uint8_t *ui_data() const { return this->ui_data_; }
  size_t ui_len() const { return this->ui_len_; }
  const std::string &auth_header() const { return this->auth_header_; }
  bool enqueue_job(const std::shared_ptr<Job> &job);

 protected:
  enum class CanState : uint8_t { kStart, kListen, kProbe, kRunning };

  class Hooks final : public obd2core::EngineHooks {
   public:
    explicit Hooks(OBD2Component *o) : o_(o) {}
    bool can_send(uint32_t id, bool ext, const uint8_t *d, uint8_t len) override;
    uint32_t millis() override;

   protected:
    OBD2Component *o_;
  };

  void service_can_();
  void restart_can_(uint32_t bitrate, bool listen_only, CanState next);
  void service_jobs_();
  void service_mqtt_();
  void apply_mqtt_settings_();
  void fill_runtime_(obd2core::RuntimeInfo &r);
  uint32_t load_saved_bitrate_();
  void save_bitrate_(uint32_t b);

  // wiring
  web_server_base::WebServerBase *web_base_{nullptr};
  std::string fw_version_, board_, auth_header_;
  const uint8_t *ui_data_{nullptr};
  size_t ui_len_{0};
  uint32_t fixed_bitrate_{0};
  std::vector<uint32_t> bitrates_;
  int tx_pin_{-1}, rx_pin_{-1};
#ifdef OBD2_CAN_ESPHOME
  canbus::Canbus *canbus_{nullptr};
#endif
#ifdef USE_MQTT
  mqtt::MQTTClientComponent *mqtt_{nullptr};
#endif
#ifdef OBD2_USE_TIME
  time::RealTimeClock *time_{nullptr};
#endif

  // state
  std::unique_ptr<CanBackend> can_;
  PrefBlobIO blob_io_;
  Hooks hooks_{this};
  std::unique_ptr<obd2core::DeviceModel> model_;
  OBD2WebHandler *handler_{nullptr};

  std::mutex job_mu_;
  std::deque<std::shared_ptr<Job>> jobs_;

  // CAN bit-rate detection
  CanState can_state_{CanState::kStart};
  size_t rate_idx_{0};
  size_t scan_tried_{0};
  uint32_t cur_bitrate_{0};
  bool cur_listen_only_{false};
  uint32_t state_since_ms_{0};
  uint32_t listen_frames_{0};
  uint32_t last_connected_ms_{0};
  uint32_t saved_bitrate_{0};
  bool can_ok_{false};

  // MQTT
  uint32_t mqtt_gen_seen_{0xFFFFFFFFu};
  bool mqtt_was_connected_{false};
  bool mqtt_active_{false};
  uint32_t last_publish_ms_{0};
  uint32_t last_status_ms_{0};
  uint32_t last_vehicle_check_ms_{0};
  uint32_t mqtt_publish_count_{0}, mqtt_publish_failures_{0};
  bool mqtt_published_ever_{false};
  uint32_t mqtt_last_ok_ms_{0};
  std::string mqtt_last_topic_;
  std::string last_vehicle_payload_;
};

}  // namespace esphome::obd2
