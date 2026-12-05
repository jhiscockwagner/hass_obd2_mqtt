#include "obd2.h"

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "obd2_web.h"

#ifdef OBD2_CAN_TWAI
#include "can_twai.h"
#endif
#ifdef OBD2_CAN_ESPHOME
#include "can_esphome.h"
#endif

#include <esp_system.h>
#include <esp_wifi.h>

namespace esphome::obd2 {

static const char *const TAG = "obd2";

// Preference "types" (NVS keys) for blob chunks: a fixed namespace well away from ESPHome's own hashes.
static constexpr uint32_t kPrefBase = 0x0BD20000u;
static constexpr uint32_t kBitrateChunk = 220;
static constexpr uint32_t kBitrateMagic = 0x4F424442;  // 'OBDB'

// ---------------------------------------------------------------------------------------------
// PrefBlobIO
ESPPreferenceObject &PrefBlobIO::pref_(uint32_t index) {
  auto it = this->prefs_.find(index);
  if (it == this->prefs_.end()) {
    it = this->prefs_.emplace(index, global_preferences->make_preference(obd2core::kChunkSize, kPrefBase + index)).first;
  }
  return it->second;
}

bool PrefBlobIO::read(uint32_t index, uint8_t *buf) { return this->pref_(index).load(buf, obd2core::kChunkSize); }

bool PrefBlobIO::write(uint32_t index, const uint8_t *buf) {
  if (!this->pref_(index).save(buf, obd2core::kChunkSize)) return false;
  // Commit immediately: keeps the transient RAM copy small and makes the write order (data chunks
  // first, commit header last) hold on flash as well.
  return global_preferences->sync();
}

// ---------------------------------------------------------------------------------------------
bool OBD2Component::Hooks::can_send(uint32_t id, bool ext, const uint8_t *d, uint8_t len) {
  return this->o_->can_ != nullptr && this->o_->can_->send(id, ext, d, len);
}
uint32_t OBD2Component::Hooks::millis() { return esphome::millis(); }

void OBD2Component::setup() {
  std::string device_id = App.get_name().c_str();
  obd2core::DeviceModel::Info info;
  info.device_id = device_id;
  info.fw_version = this->fw_version_;
  info.board = this->board_;
  this->model_.reset(new obd2core::DeviceModel(&this->hooks_, &this->blob_io_, info));
  this->model_->runtime_cb = [this](obd2core::RuntimeInfo &r) { this->fill_runtime_(r); };
  this->model_->load();
  ESP_LOGI(TAG, "configuration %s: %u PIDs (%u enabled), hash %s", this->model_->load_status().c_str(),
           static_cast<unsigned>(this->model_->config().pids.size()), static_cast<unsigned>(this->model_->enabled_count()),
           this->model_->config_hash().c_str());

#ifdef OBD2_CAN_TWAI
  this->can_.reset(new CanBackendTwai(this->tx_pin_, this->rx_pin_));
#elif defined(OBD2_CAN_ESPHOME)
  this->can_.reset(new CanBackendEsphome(this->canbus_));
#endif
  if (this->bitrates_.empty()) this->bitrates_ = {500000, 250000};
  this->saved_bitrate_ = this->load_saved_bitrate_();
  this->state_since_ms_ = millis();
  this->can_state_ = CanState::kStart;

  this->handler_ = new OBD2WebHandler(this);  // NOLINT: owned by the web server for the device lifetime
  this->web_base_->add_handler(this->handler_);
}

void OBD2Component::dump_config() {
  ESP_LOGCONFIG(TAG, "OBD2:");
  ESP_LOGCONFIG(TAG, "  Firmware: %s", this->fw_version_.c_str());
  ESP_LOGCONFIG(TAG, "  CAN backend: %s", this->can_ ? this->can_->name() : "none");
  if (this->fixed_bitrate_) {
    ESP_LOGCONFIG(TAG, "  Bit rate: %u (fixed)", static_cast<unsigned>(this->fixed_bitrate_));
  } else {
    ESP_LOGCONFIG(TAG, "  Bit rate: auto-detect (%u candidates)", static_cast<unsigned>(this->bitrates_.size()));
  }
  ESP_LOGCONFIG(TAG, "  REST auth: %s", this->auth_header_.empty() ? "disabled" : "HTTP basic");
}

// ---------------------------------------------------------------------------------------------
void OBD2Component::loop() {
  this->service_can_();
  this->service_jobs_();
  this->service_mqtt_();
}

bool OBD2Component::enqueue_job(const std::shared_ptr<Job> &job) {
  std::lock_guard<std::mutex> g(this->job_mu_);
  if (this->jobs_.size() >= 4) return false;
  this->jobs_.push_back(job);
  return true;
}

void OBD2Component::service_jobs_() {
  std::shared_ptr<Job> job;
  {
    std::lock_guard<std::mutex> g(this->job_mu_);
    if (this->jobs_.empty()) return;
    job = this->jobs_.front();
    this->jobs_.pop_front();
  }
  if (job->cancelled.load()) return;
  job->result = this->model_->route(job->method, job->path, job->query, job->body);
  job->done.store(true);
}

// ---------------------------------------------------------------------------------------------
// CAN: bit-rate detection (listen-only scan, then active probing) and steady-state operation.
void OBD2Component::restart_can_(uint32_t bitrate, bool listen_only, CanState next) {
  this->cur_bitrate_ = bitrate;
  this->cur_listen_only_ = listen_only;
  this->can_ok_ = this->can_->start(bitrate, listen_only);
  this->listen_frames_ = 0;
  this->state_since_ms_ = millis();
  this->can_state_ = next;
  if (!this->can_ok_) ESP_LOGE(TAG, "CAN controller failed to start");
}

uint32_t OBD2Component::load_saved_bitrate_() {
  uint8_t buf[obd2core::kChunkSize];
  if (!this->blob_io_.read(kBitrateChunk, buf)) return 0;
  auto rd = [&](size_t o) { return buf[o] | (buf[o + 1] << 8) | (buf[o + 2] << 16) | (static_cast<uint32_t>(buf[o + 3]) << 24); };
  if (rd(0) != kBitrateMagic || obd2core::crc32(buf, 8) != rd(8)) return 0;
  return rd(4);
}

void OBD2Component::save_bitrate_(uint32_t b) {
  if (b == this->saved_bitrate_) return;  // avoid flash writes when unchanged
  uint8_t buf[obd2core::kChunkSize] = {0};
  auto wr = [&](size_t o, uint32_t v) { buf[o] = v; buf[o + 1] = v >> 8; buf[o + 2] = v >> 16; buf[o + 3] = v >> 24; };
  wr(0, kBitrateMagic);
  wr(4, b);
  wr(8, obd2core::crc32(buf, 8));
  if (this->blob_io_.write(kBitrateChunk, buf)) this->saved_bitrate_ = b;
}

void OBD2Component::service_can_() {
  if (this->can_ == nullptr) return;
  this->can_->service();
  uint32_t now = millis();
  bool auto_detect = this->fixed_bitrate_ == 0 && this->can_->runtime_bitrate();

  // Drain received frames.
  CanRx rx;
  int budget = 64;
  while (budget-- > 0 && this->can_->receive(rx)) {
    if (this->can_state_ == CanState::kListen) this->listen_frames_++;
    else if (this->can_state_ == CanState::kProbe || this->can_state_ == CanState::kRunning)
      this->model_->engine().on_can_frame(rx.id, rx.ext, rx.data, rx.len);
  }

  switch (this->can_state_) {
    case CanState::kStart: {
      this->rate_idx_ = 0;
      this->scan_tried_ = 0;
      if (!this->fixed_bitrate_ && this->saved_bitrate_) {  // try the last known good rate first
        for (size_t i = 0; i < this->bitrates_.size(); i++)
          if (this->bitrates_[i] == this->saved_bitrate_) this->rate_idx_ = i;
      }
      uint32_t first = this->fixed_bitrate_ ? this->fixed_bitrate_ : this->bitrates_[this->rate_idx_];
      if (!auto_detect) this->restart_can_(first, false, CanState::kRunning);
      else if (this->can_->supports_listen_only()) this->restart_can_(first, true, CanState::kListen);
      else this->restart_can_(first, false, CanState::kProbe);
      break;
    }
    case CanState::kListen:
      if (this->listen_frames_ >= 3) {
        ESP_LOGI(TAG, "bus activity detected at %u bit/s", static_cast<unsigned>(this->cur_bitrate_));
        this->save_bitrate_(this->cur_bitrate_);
        this->restart_can_(this->cur_bitrate_, false, CanState::kRunning);
      } else if (now - this->state_since_ms_ > 600) {
        this->rate_idx_ = (this->rate_idx_ + 1) % this->bitrates_.size();
        if (++this->scan_tried_ >= this->bitrates_.size()) {  // nothing heard at any rate: probe actively
          this->scan_tried_ = 0;
          this->restart_can_(this->bitrates_[this->rate_idx_], false, CanState::kProbe);
        } else {
          this->restart_can_(this->bitrates_[this->rate_idx_], true, CanState::kListen);
        }
      }
      break;
    case CanState::kProbe:
      this->model_->engine().loop();
      if (this->model_->engine().connected()) {
        ESP_LOGI(TAG, "vehicle answered at %u bit/s", static_cast<unsigned>(this->cur_bitrate_));
        this->save_bitrate_(this->cur_bitrate_);
        this->can_state_ = CanState::kRunning;
        this->last_connected_ms_ = now;
      } else if (now - this->state_since_ms_ > 5000 && auto_detect) {
        this->rate_idx_ = (this->rate_idx_ + 1) % this->bitrates_.size();
        this->restart_can_(this->bitrates_[this->rate_idx_], false, CanState::kProbe);
      }
      break;
    case CanState::kRunning:
      this->model_->engine().loop();
      if (this->model_->engine().connected()) this->last_connected_ms_ = now;
      else if (auto_detect && now - this->last_connected_ms_ > 120000 && now - this->state_since_ms_ > 120000) {
        ESP_LOGI(TAG, "no vehicle for 120 s: re-running bit-rate detection");
        this->can_state_ = CanState::kStart;
      }
      break;
  }
}

// ---------------------------------------------------------------------------------------------
// MQTT: runtime-configurable use of ESPHome's native MQTT client.
void OBD2Component::apply_mqtt_settings_() {
#ifdef USE_MQTT
  if (this->mqtt_ == nullptr) return;
  const auto &s = this->model_->mqtt();
  this->mqtt_->disable();
  this->mqtt_active_ = false;
  if (!s.enabled || s.host.empty()) return;
  auto topics = this->model_->topics();
  this->mqtt_->set_broker_address(s.host);
  this->mqtt_->set_broker_port(s.port);
  this->mqtt_->set_username(s.username);
  this->mqtt_->set_password(s.password);
  this->mqtt_->set_client_id(this->model_->device_id());
  // Availability: birth "online" / last will "offline" (retained, QoS 1).
  mqtt::MQTTMessage will{topics.availability, obd2core::kPayloadOffline, 1, true};
  mqtt::MQTTMessage birth{topics.availability, obd2core::kPayloadOnline, 1, true};
  this->mqtt_->set_last_will(std::move(will));
  this->mqtt_->set_birth_message(std::move(birth));
  this->mqtt_->enable();
  this->mqtt_active_ = true;
  this->last_vehicle_payload_.clear();
  ESP_LOGI(TAG, "MQTT enabled -> %s:%u, prefix '%s'", s.host.c_str(), s.port, s.topic_prefix.c_str());
#endif
}

void OBD2Component::service_mqtt_() {
#ifdef USE_MQTT
  if (this->mqtt_ == nullptr) return;
  if (this->model_->mqtt_generation() != this->mqtt_gen_seen_) {
    this->mqtt_gen_seen_ = this->model_->mqtt_generation();
    this->apply_mqtt_settings_();
  }
  if (!this->mqtt_active_) return;
  bool connected = this->mqtt_->is_connected();
  uint32_t now = millis();
  const auto &s = this->model_->mqtt();
  auto topics = this->model_->topics();

  auto publish = [&](const std::string &topic, const std::string &payload, bool retain) {
    bool ok = this->mqtt_->publish(topic, payload, 0, retain);
    if (ok) {
      this->mqtt_publish_count_++;
      this->mqtt_published_ever_ = true;
      this->mqtt_last_ok_ms_ = now;
      this->mqtt_last_topic_ = topic;
    } else {
      this->mqtt_publish_failures_++;
    }
    return ok;
  };

  if (connected && !this->mqtt_was_connected_) {  // (re)connected: republish retained state
    this->last_vehicle_payload_.clear();
    this->last_vehicle_check_ms_ = now - 1000;
    this->last_status_ms_ = now - 60000;
    this->last_publish_ms_ = now - s.publish_interval_s * 1000;
  }
  this->mqtt_was_connected_ = connected;
  if (!connected) return;

  if (now - this->last_vehicle_check_ms_ >= 1000) {  // cheap change detection once a second, not every loop
    this->last_vehicle_check_ms_ = now;
    std::string vp = this->model_->vehicle_payload();
    if (vp != this->last_vehicle_payload_) {
      if (publish(topics.vehicle, vp, true)) this->last_vehicle_payload_ = vp;
    }
  }
  if (now - this->last_status_ms_ >= 60000) {
    this->last_status_ms_ = now;
    publish(topics.status, this->model_->status_payload(), true);
  }
  if (now - this->last_publish_ms_ >= s.publish_interval_s * 1000) {
    this->last_publish_ms_ = now;
    int64_t epoch = 0;
#ifdef OBD2_USE_TIME
    if (this->time_ != nullptr) {
      auto t = this->time_->utcnow();
      if (t.is_valid()) epoch = static_cast<int64_t>(t.timestamp);
    }
#endif
    std::string t = this->model_->telemetry_payload(epoch);
    // Skip empty telemetry ("values":{}) so an idle car does not generate traffic.
    if (t.find("\"values\":{}") == std::string::npos) publish(topics.telemetry, t, s.retain_telemetry);
  }
#endif
}

// ---------------------------------------------------------------------------------------------
void OBD2Component::fill_runtime_(obd2core::RuntimeInfo &r) {
  r.uptime_ms = millis();
  r.free_heap = esp_get_free_heap_size();
  r.min_free_heap = esp_get_minimum_free_heap_size();
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: r.reset_reason = "power-on"; break;
    case ESP_RST_SW: r.reset_reason = "software"; break;
    case ESP_RST_PANIC: r.reset_reason = "panic"; break;
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: r.reset_reason = "watchdog"; break;
    case ESP_RST_BROWNOUT: r.reset_reason = "brownout"; break;
    default: r.reset_reason = "other"; break;
  }
  wifi_ap_record_t ap;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
    r.wifi_connected = true;
    r.rssi = ap.rssi;
    r.ssid = reinterpret_cast<const char *>(ap.ssid);
  }
  if (this->can_) {
    CanHealth h = this->can_->health();
    r.can_state = h.state;
    r.can_tec = h.tec;
    r.can_rec = h.rec;
    r.can_bus_errors = h.bus_errors;
    r.can_rx_dropped = h.rx_dropped;
    switch (this->can_state_) {
      case CanState::kListen: r.can_state = "detecting (listen-only)"; break;
      case CanState::kProbe: r.can_state = "detecting (probing)"; break;
      default: break;
    }
  }
  r.can_bitrate = this->cur_bitrate_;
  r.can_listen_only = this->cur_listen_only_;
#ifdef USE_MQTT
  r.mqtt_connected = this->mqtt_ != nullptr && this->mqtt_active_ && this->mqtt_->is_connected();
#endif
  r.mqtt_published_ever = this->mqtt_published_ever_;
  r.mqtt_last_publish_ms = this->mqtt_last_ok_ms_;
  r.mqtt_last_topic = this->mqtt_last_topic_;
  r.mqtt_publish_count = this->mqtt_publish_count_;
  r.mqtt_publish_failures = this->mqtt_publish_failures_;
#ifdef OBD2_USE_TIME
  if (this->time_ != nullptr) {
    auto t = this->time_->utcnow();
    if (t.is_valid()) r.epoch_s = static_cast<int64_t>(t.timestamp);
  }
#endif
}

// ---------------------------------------------------------------------------------------------
std::string OBD2Component::vin() const { return this->model_ ? this->model_->vin() : std::string(); }
std::string OBD2Component::vehicle_text() const {
  if (!this->model_) return std::string();
  const auto &v = this->model_->config().vehicle;
  if (v.make.empty() && v.model.empty()) return std::string();
  std::string s = (v.year > 0 ? std::to_string(v.year) + " " : std::string()) + v.make + " " + v.model;
  if (!v.variant.empty()) s += " (" + v.variant + ")";
  return s;
}
bool OBD2Component::obd_connected() const { return this->model_ && this->model_->engine().connected(); }
size_t OBD2Component::configured_pid_count() const { return this->model_ ? this->model_->config().pids.size() : 0; }
size_t OBD2Component::enabled_pid_count() const { return this->model_ ? this->model_->enabled_count() : 0; }
std::string OBD2Component::mqtt_state_text() const {
#ifdef USE_MQTT
  if (!this->mqtt_active_) return "disabled";
  return this->mqtt_ != nullptr && this->mqtt_->is_connected() ? "connected" : "disconnected";
#else
  return "unavailable";
#endif
}
std::string OBD2Component::can_state_text() const {
  switch (this->can_state_) {
    case CanState::kListen: return "detecting";
    case CanState::kProbe: return "probing";
    case CanState::kRunning: return this->obd_connected() ? "connected" : "no vehicle";
    default: return "starting";
  }
}

}  // namespace esphome::obd2
