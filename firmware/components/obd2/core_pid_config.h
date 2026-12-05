// PID configuration model: parsing, validation, canonical serialization.
//
// The configuration is the contract between the Home Assistant integration (or any other
// client) and the firmware; see docs/communication_protocol.md.  Pure C++17, host-testable.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core_json_util.h"

namespace obd2core {

constexpr int kSchemaVersion = 1;
constexpr size_t kMaxPids = 200;
constexpr size_t kMaxConfigBytes = 64 * 1024;
constexpr size_t kMaxErrors = 16;
constexpr size_t kMaxMapEntries = 64;
constexpr uint32_t kMaxResponseBytes = 256;  // largest ISO-TP payload we are willing to buffer
constexpr double kMinIntervalS = 0.2;
constexpr double kMaxIntervalS = 86400.0;

// Error codes (see docs/communication_protocol.md).
namespace err {
constexpr const char *kSchema = "E_SCHEMA";
constexpr const char *kVersion = "E_VERSION";
constexpr const char *kTooLarge = "E_TOO_LARGE";
constexpr const char *kForbiddenService = "E_FORBIDDEN_SERVICE";
constexpr const char *kPidInvalid = "E_PID_INVALID";
constexpr const char *kStorage = "E_STORAGE";
constexpr const char *kBusy = "E_BUSY";
constexpr const char *kNotFound = "E_NOT_FOUND";
constexpr const char *kAuth = "E_AUTH";
}  // namespace err

struct ConfigError {
  std::string code;
  std::string path;
  std::string message;
};

struct VehicleInfo {
  std::string vin;
  std::string make;
  std::string model;
  int year = 0;
  std::string variant;
  std::string source;   // e.g. "obdb:Toyota-RAV4"
  std::string match;    // "exact" | "high" | "partial" | "manual" ...
};

struct PidDef {
  std::string id;
  std::string name;
  std::string group;
  uint32_t tx = 0;       // request CAN id
  uint32_t rx = 0;       // response CAN id
  bool extended_id = false;  // 29-bit identifiers
  int ext_addr = -1;     // ISO-TP extended addressing byte, -1 = normal addressing
  uint8_t service = 0;   // OBD service id (request)
  std::vector<uint8_t> pid;  // bytes following the service id in the request
  uint32_t bit_start = 0;    // MSB-first bit index into the data after service+pid echo
  uint32_t bit_len = 0;
  double mul = 1.0, div = 1.0, add = 0.0;
  bool is_signed = false;
  bool little_endian = false;  // byte-swap the field (OBDb "blsb"); needs byte alignment
  bool has_null_min = false, has_null_max = false;
  double null_min = 0, null_max = 0;
  std::string unit;
  std::string device_class;
  std::string state_class;
  double interval_s = 10.0;
  bool enabled = false;
  std::vector<std::pair<int64_t, std::string>> map;  // raw value -> label (enumerations)
};

struct Config {
  int schema_version = kSchemaVersion;
  VehicleInfo vehicle;
  std::vector<PidDef> pids;
};

// --- hex helpers --------------------------------------------------------------------------------
inline int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline bool parse_hex_u32(const std::string &s, uint32_t &out, size_t max_digits = 8) {
  if (s.empty() || s.size() > max_digits) return false;
  uint32_t v = 0;
  for (char c : s) {
    int n = hex_nibble(c);
    if (n < 0) return false;
    v = (v << 4) | static_cast<uint32_t>(n);
  }
  out = v;
  return true;
}

inline bool parse_hex_bytes(const std::string &s, std::vector<uint8_t> &out) {
  if (s.empty() || (s.size() % 2) != 0) return false;
  out.clear();
  for (size_t i = 0; i < s.size(); i += 2) {
    int hi = hex_nibble(s[i]), lo = hex_nibble(s[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out.push_back(static_cast<uint8_t>((hi << 4) | lo));
  }
  return true;
}

inline std::string to_hex(const uint8_t *d, size_t n) {
  static const char *k = "0123456789ABCDEF";
  std::string s;
  for (size_t i = 0; i < n; i++) {
    s.push_back(k[d[i] >> 4]);
    s.push_back(k[d[i] & 15]);
  }
  return s;
}
inline std::string to_hex(const std::vector<uint8_t> &v) { return to_hex(v.data(), v.size()); }
inline std::string to_hex_id(uint32_t id, bool ext) {
  char b[16];
  snprintf(b, sizeof b, ext ? "%08X" : "%03X", static_cast<unsigned>(id));
  return b;
}

// --- service policy -----------------------------------------------------------------------------
// The device is strictly read-only towards the vehicle.  Allowed services are an explicit
// whitelist; anything else is rejected at validation and again before transmission.
inline bool is_service_allowed(uint8_t sid) {
  switch (sid) {
    case 0x01:  // current powertrain data
    case 0x02:  // freeze frame data
    case 0x09:  // vehicle information (VIN, calibration ids)
    case 0x21:  // read data by local identifier (manufacturer, read-only)
    case 0x22:  // read data by identifier (UDS / manufacturer, read-only)
      return true;
    default:
      return false;
  }
}

inline size_t expected_pid_bytes(uint8_t sid, size_t &min_bytes) {
  switch (sid) {
    case 0x01: min_bytes = 1; return 1;
    case 0x09: min_bytes = 1; return 1;
    case 0x02: min_bytes = 2; return 2;  // pid + frame number
    case 0x22: min_bytes = 2; return 2;
    case 0x21: min_bytes = 1; return 2;
    default: min_bytes = 1; return 1;
  }
}

inline bool valid_class_token(const std::string &s) {
  if (s.size() > 32) return false;
  for (char c : s) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
  }
  return true;
}

inline bool valid_pid_id(const std::string &s) {
  if (s.empty() || s.size() > 48) return false;
  for (char c : s) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.';
    if (!ok) return false;
  }
  return true;
}

// --- parsing ------------------------------------------------------------------------------------
struct ParseResult {
  bool ok = false;
  std::vector<ConfigError> errors;
  void add(const char *code, const std::string &path, const std::string &msg) {
    if (errors.size() < kMaxErrors) errors.push_back({code, path, msg});
  }
};

namespace detail {

inline bool read_opt_number(JsonPull &r, bool &present, double &out) {
  if (r.peek() == JType::kNull) {
    present = false;
    return r.read_null();
  }
  present = true;
  return r.read_number(out);
}

inline bool read_vehicle(JsonPull &r, VehicleInfo &v) {
  if (!r.enter_object()) return false;
  std::string k;
  while (r.next_member(k)) {
    double n;
    if (k == "vin") { if (!r.read_string(v.vin, 64)) return false; }
    else if (k == "make") { if (!r.read_string(v.make, 64)) return false; }
    else if (k == "model") { if (!r.read_string(v.model, 96)) return false; }
    else if (k == "variant") { if (!r.read_string(v.variant, 96)) return false; }
    else if (k == "source") { if (!r.read_string(v.source, 96)) return false; }
    else if (k == "match") { if (!r.read_string(v.match, 32)) return false; }
    else if (k == "year") {
      if (r.peek() == JType::kNull) { if (!r.read_null()) return false; }
      else { if (!r.read_number(n)) return false; v.year = static_cast<int>(n); }
    } else if (!r.skip_value()) return false;
  }
  return r.ok();
}

// Reads a PID object.  Field-level semantic checks happen in validate_pid().
inline bool read_pid(JsonPull &r, PidDef &p, std::string &service_hex, std::string &pid_hex, std::string &tx_hex,
                     std::string &rx_hex, std::string &ext_hex, bool &has_ext) {
  if (!r.enter_object()) return false;
  std::string k;
  double n;
  bool present;
  while (r.next_member(k)) {
    if (k == "id") { if (!r.read_string(p.id, 96)) return false; }
    else if (k == "name") { if (!r.read_string(p.name, 200)) return false; }
    else if (k == "group") { if (!r.read_string(p.group, 96)) return false; }
    else if (k == "unit") { if (!r.read_string(p.unit, 64)) return false; }
    else if (k == "device_class") { if (r.peek() == JType::kNull) r.read_null(); else if (!r.read_string(p.device_class, 64)) return false; }
    else if (k == "state_class") { if (r.peek() == JType::kNull) r.read_null(); else if (!r.read_string(p.state_class, 64)) return false; }
    else if (k == "tx") { if (!r.read_string(tx_hex, 16)) return false; }
    else if (k == "rx") { if (!r.read_string(rx_hex, 16)) return false; }
    else if (k == "ext") {
      if (r.peek() == JType::kNull) { has_ext = false; if (!r.read_null()) return false; }
      else { has_ext = true; if (!r.read_string(ext_hex, 8)) return false; }
    }
    else if (k == "service") { if (!r.read_string(service_hex, 8)) return false; }
    else if (k == "pid") { if (!r.read_string(pid_hex, 16)) return false; }
    else if (k == "bit_start") { if (!r.read_number(n)) return false; p.bit_start = n < 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(n); }
    else if (k == "bit_len") { if (!r.read_number(n)) return false; p.bit_len = n < 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(n); }
    else if (k == "mul") { if (!r.read_number(p.mul)) return false; }
    else if (k == "div") { if (!r.read_number(p.div)) return false; }
    else if (k == "add") { if (!r.read_number(p.add)) return false; }
    else if (k == "signed") { if (!r.read_bool(p.is_signed)) return false; }
    else if (k == "le") { if (!r.read_bool(p.little_endian)) return false; }
    else if (k == "null_min") { if (!read_opt_number(r, present, n)) return false; p.has_null_min = present; if (present) p.null_min = n; }
    else if (k == "null_max") { if (!read_opt_number(r, present, n)) return false; p.has_null_max = present; if (present) p.null_max = n; }
    else if (k == "interval_s") { if (!r.read_number(p.interval_s)) return false; }
    else if (k == "enabled") { if (!r.read_bool(p.enabled)) return false; }
    else if (k == "map") {
      if (r.peek() == JType::kNull) { if (!r.read_null()) return false; continue; }
      if (!r.enter_object()) return false;
      std::string mk, mv;
      while (r.next_member(mk)) {
        if (!r.read_string(mv, 64)) return false;
        char *endp = nullptr;
        long long key = strtoll(mk.c_str(), &endp, 10);
        if (mk.empty() || *endp != 0) return r.fail("map keys must be integers");
        if (p.map.size() >= kMaxMapEntries) return r.fail("too many map entries");
        p.map.emplace_back(static_cast<int64_t>(key), mv);
      }
      if (!r.ok()) return false;
    }
    else if (!r.skip_value()) return false;
  }
  return r.ok();
}

inline void validate_pid(PidDef &p, size_t idx, const std::string &service_hex, const std::string &pid_hex,
                         const std::string &tx_hex, const std::string &rx_hex, const std::string &ext_hex, bool has_ext,
                         ParseResult &res) {
  std::string base = "pids[" + std::to_string(idx) + "]";
  auto bad = [&](const char *code, const char *field, const std::string &msg) {
    res.add(code, base + "." + field, msg);
  };
  if (!valid_pid_id(p.id)) bad(err::kPidInvalid, "id", "id must be 1-48 chars of [A-Za-z0-9_.-]");
  if (p.name.empty() || p.name.size() > 96) bad(err::kPidInvalid, "name", "name must be 1-96 characters");
  if (p.unit.size() > 16) bad(err::kPidInvalid, "unit", "unit too long (max 16)");
  if (p.group.size() > 64) bad(err::kPidInvalid, "group", "group too long (max 64)");
  if (!valid_class_token(p.device_class)) bad(err::kPidInvalid, "device_class", "invalid device_class token");
  if (!valid_class_token(p.state_class)) bad(err::kPidInvalid, "state_class", "invalid state_class token");

  // CAN ids
  uint32_t v = 0;
  bool tx_ok = parse_hex_u32(tx_hex, v) && (tx_hex.size() <= 3 || tx_hex.size() == 8);
  if (!tx_ok) bad(err::kPidInvalid, "tx", "tx must be 1-3 hex digits (11-bit) or 8 hex digits (29-bit)");
  else {
    p.tx = v;
    p.extended_id = tx_hex.size() == 8;
    if ((!p.extended_id && v > 0x7FF) || (p.extended_id && v > 0x1FFFFFFF))
      bad(err::kPidInvalid, "tx", "CAN id out of range");
  }
  bool rx_ok = parse_hex_u32(rx_hex, v) && (rx_hex.size() <= 3 || rx_hex.size() == 8);
  if (!rx_ok) bad(err::kPidInvalid, "rx", "rx must be 1-3 hex digits (11-bit) or 8 hex digits (29-bit)");
  else {
    p.rx = v;
    if ((rx_hex.size() == 8) != p.extended_id) bad(err::kPidInvalid, "rx", "tx and rx must use the same id width");
    if ((!p.extended_id && v > 0x7FF) || (p.extended_id && v > 0x1FFFFFFF))
      bad(err::kPidInvalid, "rx", "CAN id out of range");
  }
  if (has_ext) {
    if (ext_hex.size() != 2 || !parse_hex_u32(ext_hex, v, 2)) bad(err::kPidInvalid, "ext", "ext must be 2 hex digits");
    else p.ext_addr = static_cast<int>(v);
  }

  // Service / request bytes
  uint32_t sid = 0;
  if (service_hex.size() != 2 || !parse_hex_u32(service_hex, sid, 2)) {
    bad(err::kPidInvalid, "service", "service must be 2 hex digits");
  } else if (!is_service_allowed(static_cast<uint8_t>(sid))) {
    bad(err::kForbiddenService, "service",
        "service " + service_hex + " is not permitted (read-only whitelist: 01,02,09,21,22)");
  } else {
    p.service = static_cast<uint8_t>(sid);
    if (!parse_hex_bytes(pid_hex, p.pid)) {
      bad(err::kPidInvalid, "pid", "pid must be an even-length hex string");
    } else {
      size_t mn, mx = expected_pid_bytes(p.service, mn);
      if (p.pid.size() < mn || p.pid.size() > mx) bad(err::kPidInvalid, "pid", "wrong pid length for service");
    }
  }

  // Decoding
  if (p.bit_len < 1 || p.bit_len > 32) bad(err::kPidInvalid, "bit_len", "bit_len must be 1..32");
  if (p.bit_start > kMaxResponseBytes * 8 || p.bit_start + p.bit_len > kMaxResponseBytes * 8)
    bad(err::kPidInvalid, "bit_start", "field exceeds the maximum response size");
  if (p.little_endian && (p.bit_len % 8 != 0 || p.bit_start % 8 != 0))
    bad(err::kPidInvalid, "le", "little-endian fields must be byte aligned");
  if (!std::isfinite(p.mul) || !std::isfinite(p.div) || !std::isfinite(p.add) || p.div == 0.0)
    bad(err::kPidInvalid, "div", "mul/div/add must be finite and div non-zero");
  if (!(p.interval_s >= kMinIntervalS && p.interval_s <= kMaxIntervalS))
    bad(err::kPidInvalid, "interval_s", "interval_s must be within 0.2..86400");
}

}  // namespace detail

// Parse + validate a configuration document.  On success cfg is fully populated; on failure cfg
// contents are unspecified and must be discarded (callers keep the previous configuration).
inline ParseResult parse_config(const char *text, size_t len, Config &cfg) {
  ParseResult res;
  cfg = Config();
  if (len > kMaxConfigBytes) {
    res.add(err::kTooLarge, "", "configuration larger than " + std::to_string(kMaxConfigBytes) + " bytes");
    return res;
  }
  JsonPull r(text, len);
  if (!r.enter_object()) {
    res.add(err::kSchema, "", "document must be a JSON object: " + r.error());
    return res;
  }
  std::string k;
  bool have_version = false;
  bool pids_seen = false;
  size_t idx = 0;
  while (r.next_member(k)) {
    if (k == "schema_version") {
      double n;
      if (!r.read_number(n)) break;
      cfg.schema_version = static_cast<int>(n);
      have_version = true;
    } else if (k == "vehicle") {
      if (!detail::read_vehicle(r, cfg.vehicle)) break;
    } else if (k == "pids") {
      pids_seen = true;
      if (!r.enter_array()) break;
      while (r.next_element()) {
        if (cfg.pids.size() >= kMaxPids) {
          res.add(err::kTooLarge, "pids", "too many pids (max " + std::to_string(kMaxPids) + ")");
          return res;
        }
        PidDef p;
        std::string service_hex, pid_hex, tx_hex, rx_hex, ext_hex;
        bool has_ext = false;
        if (!detail::read_pid(r, p, service_hex, pid_hex, tx_hex, rx_hex, ext_hex, has_ext)) break;
        detail::validate_pid(p, idx, service_hex, pid_hex, tx_hex, rx_hex, ext_hex, has_ext, res);
        cfg.pids.push_back(std::move(p));
        idx++;
      }
      if (!r.ok()) break;
    } else if (!r.skip_value()) {
      break;
    }
  }
  if (r.ok()) r.finish();
  if (!r.ok()) {
    res.add(err::kSchema, "", "malformed JSON: " + r.error());
    return res;
  }
  if (!have_version) {
    res.add(err::kSchema, "schema_version", "schema_version is required");
  } else if (cfg.schema_version != kSchemaVersion) {
    res.errors.insert(res.errors.begin(),
                      ConfigError{err::kVersion, "schema_version",
                                  "unsupported schema_version " + std::to_string(cfg.schema_version) +
                                      " (device supports " + std::to_string(kSchemaVersion) + ")"});
    if (res.errors.size() > kMaxErrors) res.errors.pop_back();
  }
  if (!pids_seen) res.add(err::kSchema, "pids", "pids array is required");
  // duplicate ids
  std::vector<std::string> ids;
  ids.reserve(cfg.pids.size());
  for (auto &p : cfg.pids) ids.push_back(p.id);
  std::sort(ids.begin(), ids.end());
  for (size_t i = 1; i < ids.size(); i++) {
    if (ids[i] == ids[i - 1]) {
      res.add(err::kPidInvalid, "pids", "duplicate pid id '" + ids[i] + "'");
      break;
    }
  }
  res.ok = res.errors.empty();
  return res;
}

inline ParseResult parse_config(const std::string &s, Config &cfg) { return parse_config(s.data(), s.size(), cfg); }

// --- serialization ------------------------------------------------------------------------------
inline void write_pid(JsonWriter &w, const PidDef &p, bool include_enabled) {
  w.begin_object();
  w.kv("id", p.id).kv("name", p.name).kv("group", p.group);
  w.kv("tx", to_hex_id(p.tx, p.extended_id)).kv("rx", to_hex_id(p.rx, p.extended_id));
  w.key("ext");
  if (p.ext_addr >= 0) {
    char b[16];
    snprintf(b, sizeof b, "%02X", static_cast<unsigned>(p.ext_addr) & 0xFFu);
    w.str(b);
  } else {
    w.null();
  }
  char sb[16];
  snprintf(sb, sizeof sb, "%02X", static_cast<unsigned>(p.service));
  w.kv("service", sb).kv("pid", to_hex(p.pid));
  w.kv_i64("bit_start", p.bit_start).kv_i64("bit_len", p.bit_len);
  w.kv_num("mul", p.mul).kv_num("div", p.div).kv_num("add", p.add);
  w.kv_bool("signed", p.is_signed).kv_bool("le", p.little_endian);
  w.key("null_min");
  if (p.has_null_min) w.num(p.null_min); else w.null();
  w.key("null_max");
  if (p.has_null_max) w.num(p.null_max); else w.null();
  w.kv("unit", p.unit);
  w.key("device_class");
  if (p.device_class.empty()) w.null(); else w.str(p.device_class);
  w.key("state_class");
  if (p.state_class.empty()) w.null(); else w.str(p.state_class);
  w.kv_num("interval_s", p.interval_s);
  if (include_enabled) w.kv_bool("enabled", p.enabled);
  if (!p.map.empty()) {
    w.key("map").begin_object();
    for (auto &m : p.map) {
      w.key(std::to_string(m.first).c_str()).str(m.second);
    }
    w.end_object();
  }
  w.end_object();
}

inline void write_vehicle(JsonWriter &w, const VehicleInfo &v) {
  w.begin_object();
  w.kv("vin", v.vin).kv("make", v.make).kv("model", v.model);
  w.key("year");
  if (v.year > 0) w.i64(v.year); else w.null();
  w.kv("variant", v.variant).kv("source", v.source).kv("match", v.match);
  w.end_object();
}

// Canonical serialization.  Used for storage, GET /config and the definition hash.
inline std::string serialize_config(const Config &cfg, bool include_enabled = true) {
  std::string out;
  out.reserve(cfg.pids.size() * 300 + 256);
  JsonWriter w(out);
  w.begin_object();
  w.kv_i64("schema_version", cfg.schema_version);
  w.key("vehicle");
  write_vehicle(w, cfg.vehicle);
  w.key("pids").begin_array();
  for (auto &p : cfg.pids) write_pid(w, p, include_enabled);
  w.end_array();
  w.end_object();
  return out;
}

// Hash over definitions only (enabled flags excluded) so toggling PIDs does not change it.
inline uint32_t definition_hash(const Config &cfg) { return crc32(serialize_config(cfg, false)); }

inline std::string hash_hex(uint32_t h) {
  char b[12];
  snprintf(b, sizeof b, "%08x", static_cast<unsigned>(h));
  return b;
}

inline const PidDef *find_pid(const Config &cfg, const std::string &id) {
  for (auto &p : cfg.pids)
    if (p.id == id) return &p;
  return nullptr;
}

// Carry the device-owned "enabled" selection over from an older configuration (by pid id).
// Returns the number of preserved flags.
inline size_t preserve_selection(const Config &old_cfg, Config &new_cfg) {
  size_t n = 0;
  for (auto &p : new_cfg.pids) {
    const PidDef *o = find_pid(old_cfg, p.id);
    if (o) {
      p.enabled = o->enabled;
      n++;
    }
  }
  return n;
}

}  // namespace obd2core
