// DeviceModel: everything the firmware does that is independent of hardware and of ESPHome.
//
//  * owns the active PID configuration, the device-side enable/disable selection, MQTT settings
//  * persists them crash-safely (ConfigStore) and loads them at boot
//  * implements the versioned REST contract (docs/communication_protocol.md) as a pure function
//    route(method, path, query, body) -> (status, JSON)
//  * owns the polling Engine
//
// The ESPHome glue (obd2.cpp) only supplies CAN frames, time, flash chunks, HTTP plumbing and
// MQTT publishing.  All DeviceModel methods must be called from one thread (the ESPHome main loop).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "core_config_store.h"
#include "core_engine.h"
#include "core_mqtt_payload.h"
#include "core_pid_config.h"

namespace obd2core {

constexpr int kApiVersion = 1;
constexpr uint32_t kMqttIndex = 210;
constexpr uint32_t kMqttMagic = 0x4F42444D;  // 'OBDM'

struct MqttSettings {
  bool enabled = false;
  std::string host;
  uint16_t port = 1883;
  std::string username;
  std::string password;
  std::string topic_prefix = "obd2";
  uint32_t publish_interval_s = 10;
  bool retain_telemetry = false;
};

struct RuntimeInfo {
  uint32_t uptime_ms = 0;
  bool wifi_connected = false;
  std::string ip, ssid;
  int rssi = 0;
  uint32_t free_heap = 0, min_free_heap = 0;
  std::string can_state = "unknown";
  uint32_t can_bitrate = 0;
  bool can_listen_only = false;
  uint32_t can_bus_errors = 0, can_rx_dropped = 0;
  uint32_t can_tec = 0, can_rec = 0;
  std::string reset_reason;
  int64_t epoch_s = 0;
  // MQTT client state (owned by the glue)
  bool mqtt_connected = false;
  bool mqtt_published_ever = false;
  uint32_t mqtt_last_publish_ms = 0;  // millis() of the last successful publication
  std::string mqtt_last_topic;
  uint32_t mqtt_publish_count = 0, mqtt_publish_failures = 0;
};

struct ApiResult {
  int status = 200;
  std::string body;
};

struct ApplyOptions {
  bool dry_run = false;
  bool apply_defaults = false;
};

class DeviceModel {
 public:
  struct Info {
    std::string device_id;
    std::string fw_version;
    std::string board = "generic";
  };

  DeviceModel(EngineHooks *hooks, BlobIO *io, Info info)
      : hooks_(hooks), io_(io), info_(std::move(info)), store_(io), engine_(hooks) {}

  std::function<void(RuntimeInfo &)> runtime_cb;

  // --- boot --------------------------------------------------------------------------------
  void load() {
    std::string text;
    auto st = store_.load(text);
    load_status_ = st == ConfigStore::LoadStatus::kEmpty ? "empty"
                   : st == ConfigStore::LoadStatus::kLoaded ? "loaded" : "loaded_fallback";
    Config c;
    if (st != ConfigStore::LoadStatus::kEmpty) {
      ParseResult r = parse_config(text, c);
      if (!r.ok) {  // stored text no longer valid for this firmware (e.g. newer schema): do not run it
        load_status_ = "stored_config_rejected";
        last_error_ = r.errors.empty() ? "stored config invalid" : r.errors[0].code + ": " + r.errors[0].message;
        c = Config();
      }
    }
    cfg_ = std::move(c);
    def_hash_ = definition_hash(cfg_);
    std::vector<bool> sel;
    selection_persisted_ = false;
    if (!cfg_.pids.empty() && store_.load_selection(def_hash_, sel) && sel.size() == cfg_.pids.size()) {
      for (size_t i = 0; i < sel.size(); i++) cfg_.pids[i].enabled = sel[i];
      selection_persisted_ = true;
    }
    load_mqtt();
    engine_.set_config(&cfg_);
    config_generation_++;
  }

  Engine &engine() { return engine_; }
  const Config &config() const { return cfg_; }
  const MqttSettings &mqtt() const { return mqtt_; }
  const std::string &device_id() const { return info_.device_id; }
  uint32_t config_generation() const { return config_generation_; }
  uint32_t mqtt_generation() const { return mqtt_generation_; }
  size_t enabled_count() const {
    size_t n = 0;
    for (auto &p : cfg_.pids) n += p.enabled ? 1 : 0;
    return n;
  }
  std::string config_hash() const { return hash_hex(def_hash_); }
  // Best known VIN: live from the vehicle, else the one in the configuration.
  std::string vin() const { return !engine_.vin().empty() ? engine_.vin() : cfg_.vehicle.vin; }
  const std::string &load_status() const { return load_status_; }

  // --- REST routing -----------------------------------------------------------------------
  // `path` excludes the query string.  `query` is the raw query string (without '?').
  ApiResult route(const std::string &method, const std::string &path, const std::string &query,
                  const std::string &body) {
    const std::string prefix = "/api/v1";
    if (path.compare(0, prefix.size(), prefix) != 0) return error(404, err::kNotFound, "unknown endpoint");
    std::string p = path.substr(prefix.size());
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    bool get = method == "GET", post = method == "POST";
    if (!get && !post) return error(405, err::kSchema, "only GET and POST are supported");

    if (p == "/info" && get) return api_info();
    if (p == "/status" && get) return api_status();
    if (p == "/vehicle" && get) return api_vehicle();
    if (p == "/vin/read" && post) { engine_.request_vin_refresh(); return ok_body("\"requested\":true"); }
    if (p == "/config" && get) return api_get_config();
    if (p == "/config" && post) {
      ApplyOptions o;
      o.dry_run = query_flag(query, "dry_run");
      o.apply_defaults = query_flag(query, "apply_defaults");
      return api_post_config(body, o);
    }
    if (p == "/pids" && get) return api_get_pids();
    if (p == "/pids" && post) return api_post_pids(body);
    if (p.compare(0, 6, "/pids/") == 0 && post) return api_post_pid(p.substr(6), body);
    if (p == "/diagnostics" && get) return api_diagnostics();
    if (p == "/mqtt" && get) return api_get_mqtt();
    if (p == "/mqtt" && post) return api_post_mqtt(body);
    return error(404, err::kNotFound, "unknown endpoint");
  }

  // --- periodic telemetry helpers used by the glue ----------------------------------------
  std::string telemetry_payload(int64_t epoch_s) {
    return build_telemetry_payload(info_.device_id, cfg_, engine_.states(), hooks_->millis(), epoch_s);
  }
  std::string vehicle_payload() { return build_vehicle_payload(info_.device_id, cfg_.vehicle, engine_.vin()); }
  std::string status_payload() {
    RuntimeInfo rt = runtime();
    StatusInfo si;
    si.fw_version = info_.fw_version;
    si.device_id = info_.device_id;
    si.obd_connected = engine_.connected();
    si.obd_mode = addr_mode_str();
    si.uptime_s = rt.uptime_ms / 1000;
    si.pids_configured = cfg_.pids.size();
    si.pids_enabled = enabled_count();
    si.config_hash = config_hash();
    si.vin = vin();
    si.mqtt_connected = rt.mqtt_connected;
    si.frames_rx = engine_.frames_rx();
    si.frames_tx = engine_.frames_tx();
    return build_status_payload(si);
  }
  TopicSet topics() const { return make_topics(mqtt_.topic_prefix, info_.device_id); }

 private:
  // -- helpers -------------------------------------------------------------------------------
  RuntimeInfo runtime() {
    RuntimeInfo r;
    if (runtime_cb) runtime_cb(r);
    return r;
  }

  const char *addr_mode_str() const {
    switch (engine_.addr_mode()) {
      case AddrMode::k11Bit: return "11bit";
      case AddrMode::k29Bit: return "29bit";
      default: return "unknown";
    }
  }

  static bool query_flag(const std::string &q, const char *name) {
    size_t pos = 0;
    while (pos <= q.size()) {
      size_t amp = q.find('&', pos);
      std::string kv = q.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
      size_t eq = kv.find('=');
      std::string k = kv.substr(0, eq), v = eq == std::string::npos ? "1" : kv.substr(eq + 1);
      if (k == name) return v == "1" || v == "true" || v == "yes";
      if (amp == std::string::npos) break;
      pos = amp + 1;
    }
    return false;
  }

  static int http_status_for(const std::string &code) {
    if (code == err::kSchema) return 400;
    if (code == err::kTooLarge) return 413;
    if (code == err::kStorage) return 500;
    if (code == err::kBusy) return 409;
    if (code == err::kNotFound) return 404;
    if (code == err::kAuth) return 401;
    return 422;  // E_VERSION, E_FORBIDDEN_SERVICE, E_PID_INVALID: well-formed but unacceptable
  }

  ApiResult error(int status, const char *code, const std::string &msg,
                  const std::vector<ConfigError> *details = nullptr) {
    ApiResult r;
    r.status = status;
    JsonWriter w(r.body);
    w.begin_object().kv_bool("ok", false);
    w.key("error").begin_object().kv("code", code).kv("message", msg).end_object();
    if (details) {
      w.key("errors").begin_array();
      for (auto &e : *details)
        w.begin_object().kv("code", e.code).kv("path", e.path).kv("message", e.message).end_object();
      w.end_array();
    }
    w.end_object();
    last_error_ = std::string(code) + ": " + msg;
    return r;
  }

  ApiResult ok_body(const std::string &fields) {
    ApiResult r;
    r.body = "{\"ok\":true" + (fields.empty() ? std::string() : "," + fields) + "}";
    return r;
  }

  // -- GET endpoints -------------------------------------------------------------------------
  ApiResult api_info() {
    ApiResult r;
    JsonWriter w(r.body);
    w.begin_object().kv_bool("ok", true);
    w.kv("device_id", info_.device_id).kv("fw_version", info_.fw_version).kv("board", info_.board);
    w.kv_i64("api_version", kApiVersion).kv_i64("schema_version", kSchemaVersion);
    w.key("limits").begin_object().kv_i64("max_pids", kMaxPids).kv_i64("max_config_bytes", kMaxConfigBytes)
        .kv_num("min_interval_s", kMinIntervalS).end_object();
    w.key("services").begin_array();
    for (const char *s : {"01", "02", "09", "21", "22"}) w.str(s);
    w.end_array();
    w.key("capabilities").begin_array();
    for (const char *s : {"config", "pids", "mqtt", "vin", "diagnostics"}) w.str(s);
    w.end_array();
    w.end_object();
    return r;
  }

  ApiResult api_vehicle() {
    ApiResult r;
    JsonWriter w(r.body);
    w.begin_object().kv_bool("ok", true);
    w.kv("vin", vin()).kv_bool("vin_from_vehicle", !engine_.vin().empty());
    w.kv("addressing", addr_mode_str()).kv_bool("obd_connected", engine_.connected());
    w.key("configured").begin_object();
    w.kv("vin", cfg_.vehicle.vin).kv("make", cfg_.vehicle.make).kv("model", cfg_.vehicle.model);
    w.key("year");
    if (cfg_.vehicle.year > 0) w.i64(cfg_.vehicle.year); else w.null();
    w.kv("variant", cfg_.vehicle.variant).kv("source", cfg_.vehicle.source).kv("match", cfg_.vehicle.match);
    w.end_object();
    w.key("responders").begin_array();
    for (uint32_t id : engine_.responders()) w.str(to_hex_id(id, engine_.addr_mode() == AddrMode::k29Bit));
    w.end_array();
    w.key("supported_pids_00_1f");
    if (engine_.supported_pid_bitmap().size() == 4) w.str(to_hex(engine_.supported_pid_bitmap())); else w.null();
    w.end_object();
    return r;
  }

  ApiResult api_status() {
    RuntimeInfo rt = runtime();
    uint32_t now = hooks_->millis();
    ApiResult r;
    JsonWriter w(r.body);
    w.begin_object().kv_bool("ok", true);
    w.kv("device_id", info_.device_id).kv("fw_version", info_.fw_version).kv_i64("uptime_s", rt.uptime_ms / 1000);
    w.key("obd").begin_object();
    w.kv_bool("connected", engine_.connected()).kv("addressing", addr_mode_str()).kv("vin", vin());
    w.key("last_response_age_ms");
    if (engine_.ever_ok()) w.i64(static_cast<uint32_t>(now - engine_.last_ok_ms())); else w.null();
    w.end_object();
    w.key("can").begin_object().kv("state", rt.can_state).kv_i64("bitrate", rt.can_bitrate)
        .kv_bool("listen_only", rt.can_listen_only).kv_i64("frames_rx", engine_.frames_rx())
        .kv_i64("frames_tx", engine_.frames_tx()).kv_i64("tx_failures", engine_.tx_failures()).end_object();
    w.key("pids").begin_object().kv_i64("configured", static_cast<int64_t>(cfg_.pids.size()))
        .kv_i64("enabled", static_cast<int64_t>(enabled_count()))
        .kv_i64("request_groups", static_cast<int64_t>(engine_.group_count())).end_object();
    w.kv("config_hash", config_hash()).kv_i64("config_generation", config_generation_);
    w.key("mqtt").begin_object().kv_bool("enabled", mqtt_.enabled).kv_bool("connected", rt.mqtt_connected)
        .kv_i64("publish_count", rt.mqtt_publish_count).kv_i64("publish_failures", rt.mqtt_publish_failures);
    w.key("last_publish_age_ms");
    if (rt.mqtt_published_ever) w.i64(static_cast<uint32_t>(now - rt.mqtt_last_publish_ms)); else w.null();
    w.kv("last_topic", rt.mqtt_last_topic).end_object();
    w.key("wifi").begin_object().kv_bool("connected", rt.wifi_connected).kv("ip", rt.ip).kv("ssid", rt.ssid)
        .kv_i64("rssi", rt.rssi).end_object();
    w.end_object();
    return r;
  }

  ApiResult api_get_config() {
    ApiResult r;
    // The stored/active configuration (device's current enabled flags included).
    r.body = "{\"ok\":true,\"config_hash\":\"" + config_hash() + "\",\"config\":" + serialize_config(cfg_, true) + "}";
    return r;
  }

  void write_pid_runtime(JsonWriter &w, size_t i) {
    const PidDef &p = cfg_.pids[i];
    const PidState &s = engine_.states()[i];
    uint32_t now = hooks_->millis();
    w.begin_object();
    w.kv("id", p.id).kv("name", p.name).kv("group", p.group).kv("unit", p.unit);
    w.key("device_class");
    if (p.device_class.empty()) w.null(); else w.str(p.device_class);
    w.key("state_class");
    if (p.state_class.empty()) w.null(); else w.str(p.state_class);
    w.kv_bool("enabled", p.enabled).kv_num("interval_s", p.interval_s);
    char sb[16];
    snprintf(sb, sizeof sb, "%02X", static_cast<unsigned>(p.service));
    w.kv("service", sb).kv("pid", to_hex(p.pid)).kv("tx", to_hex_id(p.tx, p.extended_id)).kv("rx", to_hex_id(p.rx, p.extended_id));
    if (!p.map.empty()) {
      w.key("options").begin_array();
      for (auto &m : p.map) w.str(m.second);
      w.end_array();
    }
    w.key("state").begin_object();
    w.kv_bool("has_value", s.has_value);
    w.key("value");
    if (s.has_value && s.valid) w.num(s.value); else w.null();
    w.key("text");
    if (s.has_value && s.valid && s.has_text) w.str(s.text); else w.null();
    w.key("age_ms");
    if (s.has_value) w.i64(static_cast<uint32_t>(now - s.ts_ms)); else w.null();
    w.kv("error", s.error).kv_i64("ok_count", s.ok_count).kv_i64("error_count", s.error_count);
    w.end_object();
    const GroupStats *g = engine_.group_stats_for_pid(i);
    w.key("stats");
    if (g) {
      w.begin_object().kv_i64("requests", g->requests).kv_i64("ok", g->ok).kv_i64("timeouts", g->timeouts)
          .kv_i64("negative", g->negative).kv_i64("malformed", g->malformed).kv("last_error", g->last_error).end_object();
    } else {
      w.null();
    }
    w.end_object();
  }

  ApiResult api_get_pids() {
    ApiResult r;
    JsonWriter w(r.body);
    w.begin_object().kv_bool("ok", true).kv("config_hash", config_hash());
    w.kv_i64("configured", static_cast<int64_t>(cfg_.pids.size())).kv_i64("enabled", static_cast<int64_t>(enabled_count()));
    w.kv_bool("selection_persisted", selection_persisted_);
    w.key("pids").begin_array();
    for (size_t i = 0; i < cfg_.pids.size(); i++) write_pid_runtime(w, i);
    w.end_array().end_object();
    return r;
  }

  ApiResult api_diagnostics() {
    RuntimeInfo rt = runtime();
    uint32_t now = hooks_->millis();
    ApiResult r;
    JsonWriter w(r.body);
    w.begin_object().kv_bool("ok", true);
    w.key("system").begin_object().kv_i64("uptime_s", rt.uptime_ms / 1000).kv_i64("free_heap", rt.free_heap)
        .kv_i64("min_free_heap", rt.min_free_heap).kv("reset_reason", rt.reset_reason).end_object();
    w.key("can").begin_object().kv("state", rt.can_state).kv_i64("bitrate", rt.can_bitrate)
        .kv_bool("listen_only", rt.can_listen_only).kv_i64("tec", rt.can_tec).kv_i64("rec", rt.can_rec)
        .kv_i64("bus_errors", rt.can_bus_errors).kv_i64("rx_dropped", rt.can_rx_dropped).end_object();
    w.key("storage").begin_object().kv("load_status", load_status_).kv_i64("active_slot", store_.active_slot())
        .kv_i64("generation", store_.generation()).kv_bool("damaged", store_.damaged())
        .kv_bool("selection_persisted", selection_persisted_).end_object();
    w.kv("last_error", last_error_);
    w.key("events").begin_array();
    for (auto &e : engine_.log())
      w.begin_object().kv_i64("age_ms", static_cast<uint32_t>(now - e.ms)).kv("text", e.text).end_object();
    w.end_array();
    w.end_object();
    return r;
  }

  // -- POST /config -------------------------------------------------------------------------
  ApiResult api_post_config(const std::string &body, const ApplyOptions &opt) {
    Config incoming;
    ParseResult pr = parse_config(body, incoming);
    if (!pr.ok) {
      const std::string &c = pr.errors[0].code;
      return error(http_status_for(c), pr.errors[0].code.c_str(), pr.errors[0].message, &pr.errors);
    }
    uint32_t new_hash = definition_hash(incoming);
    Config merged = incoming;  // `incoming` keeps the sender's defaults (stored); `merged` is what runs
    size_t preserved = 0;
    if (!opt.apply_defaults) preserved = preserve_selection(cfg_, merged);
    size_t merged_enabled = 0;
    for (auto &p : merged.pids) merged_enabled += p.enabled ? 1 : 0;

    uint32_t crc = crc32(body);
    std::string fields = "\"received_bytes\":" + std::to_string(body.size()) + ",\"body_crc32\":\"" + hash_hex(crc) +
                         "\",\"config_hash\":\"" + hash_hex(new_hash) + "\",\"pid_count\":" +
                         std::to_string(merged.pids.size()) + ",\"enabled_count\":" + std::to_string(merged_enabled) +
                         ",\"preserved_selection\":" + std::to_string(preserved);
    if (opt.dry_run) {
      return ok_body(fields + ",\"dry_run\":true,\"persisted\":false,\"would_change\":" +
                     std::string(new_hash != def_hash_ ? "true" : "false"));
    }

    bool cfg_changed = false, sel_changed = false;
    std::string old_text = serialize_config(cfg_, true);
    std::string new_text = serialize_config(incoming, true);
    bool need_cfg_write = new_hash != def_hash_ || cfg_.pids.empty();
    if (need_cfg_write) {
      if (!store_.save(new_text, cfg_changed)) return error(500, err::kStorage, "failed to persist configuration; previous configuration kept");
    }
    std::vector<bool> bits;
    for (auto &p : merged.pids) bits.push_back(p.enabled);
    if (!store_.save_selection(new_hash, bits, sel_changed)) {
      if (need_cfg_write && !cfg_.pids.empty()) {
        bool ch;
        store_.save(old_text, ch);  // roll back the definitions so flash stays consistent with RAM
      }
      return error(500, err::kStorage, "failed to persist selection; previous configuration kept");
    }
    // Commit to RAM only after everything is on flash.
    cfg_ = std::move(merged);
    def_hash_ = new_hash;
    selection_persisted_ = true;
    config_generation_++;
    engine_.set_config(&cfg_);
    return ok_body(fields + ",\"dry_run\":false,\"persisted\":true,\"flash_written\":" +
                   std::string((cfg_changed || sel_changed) ? "true" : "false"));
  }

  // -- selection ----------------------------------------------------------------------------
  ApiResult commit_selection(const std::vector<bool> &bits) {
    bool changed = false;
    if (!store_.save_selection(def_hash_, bits, changed))
      return error(500, err::kStorage, "failed to persist selection; previous selection kept");
    for (size_t i = 0; i < bits.size(); i++) cfg_.pids[i].enabled = bits[i];
    selection_persisted_ = true;
    engine_.rebuild(true);
    config_generation_++;
    return ok_body("\"persisted\":true,\"enabled_count\":" + std::to_string(enabled_count()) + ",\"flash_written\":" +
                   std::string(changed ? "true" : "false"));
  }

  // body: {"enabled":["id",...]}  -> exact set;   {"set":{"id":true,"id2":false}} -> partial update
  ApiResult api_post_pids(const std::string &body) {
    JsonPull r(body.data(), body.size());
    std::vector<std::string> exact;
    std::vector<std::pair<std::string, bool>> partial;
    bool have_exact = false, have_set = false;
    if (!r.enter_object()) return error(400, err::kSchema, "body must be a JSON object");
    std::string k;
    while (r.next_member(k)) {
      if (k == "enabled") {
        have_exact = true;
        if (!r.enter_array()) break;
        while (r.next_element()) {
          std::string id;
          if (!r.read_string(id, 96)) break;
          exact.push_back(id);
        }
        if (!r.ok()) break;
      } else if (k == "set") {
        have_set = true;
        if (!r.enter_object()) break;
        std::string id;
        while (r.next_member(id)) {
          bool b;
          if (!r.read_bool(b)) break;
          partial.emplace_back(id, b);
        }
        if (!r.ok()) break;
      } else if (!r.skip_value()) {
        break;
      }
    }
    if (r.ok()) r.finish();
    if (!r.ok()) return error(400, err::kSchema, "malformed JSON: " + r.error());
    if (have_exact == have_set) return error(400, err::kSchema, "provide exactly one of 'enabled' (array) or 'set' (object)");
    std::vector<bool> bits;
    for (auto &p : cfg_.pids) bits.push_back(have_exact ? false : p.enabled);
    std::vector<ConfigError> unknown;
    auto idx_of = [&](const std::string &id) -> int {
      for (size_t i = 0; i < cfg_.pids.size(); i++)
        if (cfg_.pids[i].id == id) return static_cast<int>(i);
      return -1;
    };
    if (have_exact) {
      for (auto &id : exact) {
        int i = idx_of(id);
        if (i < 0) unknown.push_back({err::kNotFound, "enabled", "unknown pid '" + id + "'"});
        else bits[i] = true;
      }
    } else {
      for (auto &kv : partial) {
        int i = idx_of(kv.first);
        if (i < 0) unknown.push_back({err::kNotFound, "set", "unknown pid '" + kv.first + "'"});
        else bits[i] = kv.second;
      }
    }
    if (!unknown.empty()) return error(404, err::kNotFound, "unknown pid id(s); nothing changed", &unknown);
    return commit_selection(bits);
  }

  ApiResult api_post_pid(const std::string &id, const std::string &body) {
    JsonPull r(body.data(), body.size());
    bool val = false, have = false;
    if (!r.enter_object()) return error(400, err::kSchema, "body must be a JSON object");
    std::string k;
    while (r.next_member(k)) {
      if (k == "enabled") { if (!r.read_bool(val)) break; have = true; }
      else if (!r.skip_value()) break;
    }
    if (r.ok()) r.finish();
    if (!r.ok()) return error(400, err::kSchema, "malformed JSON: " + r.error());
    if (!have) return error(400, err::kSchema, "'enabled' (boolean) is required");
    std::vector<bool> bits;
    int idx = -1;
    for (size_t i = 0; i < cfg_.pids.size(); i++) {
      bits.push_back(cfg_.pids[i].enabled);
      if (cfg_.pids[i].id == id) idx = static_cast<int>(i);
    }
    if (idx < 0) return error(404, err::kNotFound, "unknown pid '" + id + "'");
    bits[idx] = val;
    return commit_selection(bits);
  }

  // -- MQTT settings ------------------------------------------------------------------------
  ApiResult api_get_mqtt() {
    RuntimeInfo rt = runtime();
    ApiResult r;
    JsonWriter w(r.body);
    w.begin_object().kv_bool("ok", true);
    w.kv_bool("enabled", mqtt_.enabled).kv("host", mqtt_.host).kv_i64("port", mqtt_.port)
        .kv("username", mqtt_.username).kv_bool("password_set", !mqtt_.password.empty())
        .kv("topic_prefix", mqtt_.topic_prefix).kv_i64("publish_interval_s", mqtt_.publish_interval_s)
        .kv_bool("retain_telemetry", mqtt_.retain_telemetry);
    TopicSet t = topics();
    w.key("topics").begin_object().kv("availability", t.availability).kv("vehicle", t.vehicle)
        .kv("telemetry", t.telemetry).kv("status", t.status).end_object();
    w.kv_bool("connected", rt.mqtt_connected);
    w.end_object();
    return r;
  }

  ApiResult api_post_mqtt(const std::string &body) {
    MqttSettings n = mqtt_;
    JsonPull r(body.data(), body.size());
    std::vector<ConfigError> errs;
    if (!r.enter_object()) return error(400, err::kSchema, "body must be a JSON object");
    std::string k;
    double num;
    while (r.next_member(k)) {
      if (k == "enabled") { if (!r.read_bool(n.enabled)) break; }
      else if (k == "host") { if (!r.read_string(n.host, 256)) break; }
      else if (k == "port") { if (!r.read_number(num)) break; n.port = (num >= 1 && num <= 65535) ? static_cast<uint16_t>(num) : 0; }
      else if (k == "username") { if (!r.read_string(n.username, 256)) break; }
      else if (k == "password") { if (!r.read_string(n.password, 256)) break; }
      else if (k == "topic_prefix") { if (!r.read_string(n.topic_prefix, 256)) break; }
      else if (k == "publish_interval_s") { if (!r.read_number(num)) break; n.publish_interval_s = (num >= 1 && num <= 3600) ? static_cast<uint32_t>(num) : 0; }
      else if (k == "retain_telemetry") { if (!r.read_bool(n.retain_telemetry)) break; }
      else if (!r.skip_value()) break;
    }
    if (r.ok()) r.finish();
    if (!r.ok()) return error(400, err::kSchema, "malformed JSON: " + r.error());
    if (n.port == 0) errs.push_back({err::kSchema, "port", "port must be 1..65535"});
    if (n.publish_interval_s == 0) errs.push_back({err::kSchema, "publish_interval_s", "must be 1..3600"});
    if (!valid_topic_prefix(n.topic_prefix)) errs.push_back({err::kSchema, "topic_prefix", "1-64 chars, no wildcards/spaces, no leading '/'"});
    if (n.host.size() > 128) errs.push_back({err::kSchema, "host", "host too long"});
    for (char c : n.host)
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':' || c == '_')) {
        errs.push_back({err::kSchema, "host", "host contains invalid characters"});
        break;
      }
    if (n.enabled && n.host.empty()) errs.push_back({err::kSchema, "host", "host is required when enabled"});
    if (n.username.size() > 64 || n.password.size() > 128) errs.push_back({err::kSchema, "username", "credentials too long"});
    if (!errs.empty()) return error(400, err::kSchema, "invalid MQTT settings; nothing changed", &errs);
    if (!save_mqtt(n)) return error(500, err::kStorage, "failed to persist MQTT settings; previous settings kept");
    mqtt_ = n;
    mqtt_generation_++;
    return ok_body("\"persisted\":true");
  }

  // MQTT settings persistence: one chunk: magic | len | JSON | crc32
  bool save_mqtt(const MqttSettings &m) {
    std::string j;
    JsonWriter w(j);
    w.begin_object().kv_bool("enabled", m.enabled).kv("host", m.host).kv_i64("port", m.port).kv("username", m.username)
        .kv("password", m.password).kv("topic_prefix", m.topic_prefix).kv_i64("publish_interval_s", m.publish_interval_s)
        .kv_bool("retain_telemetry", m.retain_telemetry).end_object();
    if (j.size() + 16 > kChunkSize) return false;
    Chunk c;
    uint8_t *b = c.p();
    memset(b, 0, kChunkSize);
    put32(b, kMqttMagic);
    put32(b + 4, static_cast<uint32_t>(j.size()));
    memcpy(b + 8, j.data(), j.size());
    put32(b + 8 + j.size(), crc32(b, 8 + j.size()));
    Chunk cur;
    if (io_->read(kMqttIndex, cur.p()) && memcmp(cur.p(), b, 12 + j.size()) == 0) return true;  // unchanged
    return io_->write(kMqttIndex, b);
  }

  void load_mqtt() {
    Chunk c;
    uint8_t *b = c.p();
    if (!io_->read(kMqttIndex, b)) return;
    if (get32(b) != kMqttMagic) return;
    uint32_t len = get32(b + 4);
    if (len + 12 > kChunkSize) return;
    if (crc32(b, 8 + len) != get32(b + 8 + len)) return;
    JsonPull r(reinterpret_cast<const char *>(b + 8), len);
    MqttSettings m;
    if (!r.enter_object()) return;
    std::string k;
    double num;
    while (r.next_member(k)) {
      if (k == "enabled") r.read_bool(m.enabled);
      else if (k == "host") r.read_string(m.host, 256);
      else if (k == "port") { if (r.read_number(num)) m.port = static_cast<uint16_t>(num); }
      else if (k == "username") r.read_string(m.username, 256);
      else if (k == "password") r.read_string(m.password, 256);
      else if (k == "topic_prefix") r.read_string(m.topic_prefix, 256);
      else if (k == "publish_interval_s") { if (r.read_number(num)) m.publish_interval_s = static_cast<uint32_t>(num); }
      else if (k == "retain_telemetry") r.read_bool(m.retain_telemetry);
      else r.skip_value();
    }
    if (r.ok() && valid_topic_prefix(m.topic_prefix) && m.publish_interval_s >= 1) mqtt_ = m;
  }

  static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
  static uint32_t get32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }

  EngineHooks *hooks_;
  BlobIO *io_;
  Info info_;
  ConfigStore store_;
  Engine engine_;
  Config cfg_;
  uint32_t def_hash_ = 0;
  uint32_t config_generation_ = 0;
  uint32_t mqtt_generation_ = 0;
  MqttSettings mqtt_;
  bool selection_persisted_ = false;
  std::string load_status_ = "unloaded";
  std::string last_error_;
};

}  // namespace obd2core
