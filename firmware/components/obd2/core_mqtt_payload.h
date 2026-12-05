// JSON payload builders for MQTT telemetry / status / vehicle / availability topics.
#pragma once

#include <string>
#include <vector>

#include "core_engine.h"
#include "core_pid_config.h"

namespace obd2core {

struct TopicSet {
  std::string availability, vehicle, telemetry, status;
};

inline TopicSet make_topics(const std::string &prefix, const std::string &device_id) {
  std::string base = prefix;
  while (!base.empty() && base.back() == '/') base.pop_back();
  base += "/" + device_id + "/";
  return {base + "availability", base + "vehicle", base + "telemetry", base + "status"};
}

// Topic prefix rules: 1-64 chars, no wildcards, no leading '/', no NULs.
inline bool valid_topic_prefix(const std::string &s) {
  if (s.empty() || s.size() > 64 || s[0] == '/') return false;
  for (char c : s) {
    if (c == '#' || c == '+' || c == '\0' || c == ' ') return false;
  }
  return true;
}

constexpr const char *kPayloadOnline = "online";
constexpr const char *kPayloadOffline = "offline";

inline std::string build_vehicle_payload(const std::string &device_id, const VehicleInfo &v, const std::string &live_vin) {
  std::string out;
  JsonWriter w(out);
  w.begin_object();
  w.kv_i64("schema", 1).kv("device_id", device_id);
  w.kv("vin", live_vin.empty() ? v.vin : live_vin);
  w.kv("make", v.make).kv("model", v.model);
  w.key("year");
  if (v.year > 0) w.i64(v.year); else w.null();
  w.kv("variant", v.variant).kv("source", v.source);
  w.end_object();
  return out;
}

// `epoch_s` is 0 when wall-clock time is unavailable (then "ts" is null).
// Includes enabled PIDs that have at least one sample; invalid samples are emitted as null.
inline std::string build_telemetry_payload(const std::string &device_id, const Config &cfg,
                                           const std::vector<PidState> &st, uint32_t now_ms, int64_t epoch_s) {
  std::string out;
  JsonWriter w(out);
  w.begin_object();
  w.kv_i64("schema", 1).kv("device_id", device_id);
  w.key("ts");
  if (epoch_s > 0) w.i64(epoch_s); else w.null();
  w.kv_i64("uptime_s", now_ms / 1000);
  w.key("values").begin_object();
  for (size_t i = 0; i < cfg.pids.size() && i < st.size(); i++) {
    const PidDef &p = cfg.pids[i];
    const PidState &s = st[i];
    if (!p.enabled || !s.has_value) continue;
    w.key(p.id.c_str()).begin_object();
    w.key("value");
    if (s.valid) w.num(s.value); else w.null();
    if (s.valid && s.has_text) w.kv("text", s.text);
    w.kv("unit", p.unit);
    w.kv_i64("age_ms", static_cast<int64_t>(static_cast<uint32_t>(now_ms - s.ts_ms)));
    w.end_object();
  }
  w.end_object();
  w.end_object();
  return out;
}

struct StatusInfo {
  std::string fw_version;
  std::string device_id;
  bool obd_connected = false;
  const char *obd_mode = "unknown";
  uint32_t uptime_s = 0;
  size_t pids_configured = 0, pids_enabled = 0;
  std::string config_hash;
  std::string vin;
  bool mqtt_connected = false;
  uint32_t frames_rx = 0, frames_tx = 0;
};

inline std::string build_status_payload(const StatusInfo &s) {
  std::string out;
  JsonWriter w(out);
  w.begin_object();
  w.kv_i64("schema", 1).kv("device_id", s.device_id).kv("fw_version", s.fw_version);
  w.key("obd").begin_object().kv_bool("connected", s.obd_connected).kv("addressing", s.obd_mode).end_object();
  w.kv_i64("uptime_s", s.uptime_s);
  w.key("pids").begin_object().kv_i64("configured", static_cast<int64_t>(s.pids_configured))
      .kv_i64("enabled", static_cast<int64_t>(s.pids_enabled)).end_object();
  w.kv("config_hash", s.config_hash).kv("vin", s.vin);
  w.kv_bool("mqtt_connected", s.mqtt_connected);
  w.key("can").begin_object().kv_i64("frames_rx", s.frames_rx).kv_i64("frames_tx", s.frames_tx).end_object();
  w.end_object();
  return out;
}

}  // namespace obd2core
