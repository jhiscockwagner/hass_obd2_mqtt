// Minimal, allocation-light JSON pull parser and writer.
//
// Why not a DOM / ArduinoJson: a full PID configuration can be tens of KB; a DOM
// representation would multiply that on a microcontroller heap.  The pull parser
// walks the text once and the caller builds the typed structures it needs.
//
// Pure C++17, no ESPHome / ESP-IDF includes (host-testable).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace obd2core {

constexpr int kJsonMaxDepth = 12;

enum class JType : uint8_t { kNull, kBool, kNumber, kString, kObject, kArray, kEnd, kError };

class JsonPull {
 public:
  JsonPull(const char *text, size_t len) : p_(text), end_(text + len) {}

  bool ok() const { return err_.empty(); }
  const std::string &error() const { return err_; }
  size_t offset(const char *base) const { return static_cast<size_t>(p_ - base); }

  // Peek at the type of the next value without consuming it.
  JType peek() {
    skip_ws();
    if (!ok() || p_ >= end_) return JType::kError;
    switch (*p_) {
      case '{': return JType::kObject;
      case '[': return JType::kArray;
      case '"': return JType::kString;
      case 't': case 'f': return JType::kBool;
      case 'n': return JType::kNull;
      case '}': case ']': return JType::kEnd;
      default:
        if (*p_ == '-' || (*p_ >= '0' && *p_ <= '9')) return JType::kNumber;
        return JType::kError;
    }
  }

  bool enter_object() { return enter('{'); }
  bool enter_array() { return enter('['); }

  // Iterates object members.  Returns true and sets `key` while members remain.
  // The caller must consume the member's value (read_* or skip_value) before the next call.
  bool next_member(std::string &key) {
    if (!ok()) return false;
    skip_ws();
    if (p_ >= end_) return fail("unexpected end of input in object");
    if (*p_ == '}') {
      p_++;
      depth_--;
      first_.pop_back_();
      return false;
    }
    if (!first_.top()) {
      if (*p_ != ',') return fail("expected ',' or '}'");
      p_++;
      skip_ws();
    }
    first_.set_not_first();
    if (!read_string(key)) return false;
    skip_ws();
    if (p_ >= end_ || *p_ != ':') return fail("expected ':'");
    p_++;
    return true;
  }

  // Iterates array elements.  Returns true while elements remain.
  bool next_element() {
    if (!ok()) return false;
    skip_ws();
    if (p_ >= end_) return fail("unexpected end of input in array");
    if (*p_ == ']') {
      p_++;
      depth_--;
      first_.pop_back_();
      return false;
    }
    if (!first_.top()) {
      if (*p_ != ',') return fail("expected ',' or ']'");
      p_++;
    }
    first_.set_not_first();
    return true;
  }

  bool read_string(std::string &out, size_t max_len = 4096) {
    skip_ws();
    if (!ok()) return false;
    if (p_ >= end_ || *p_ != '"') return fail("expected string");
    p_++;
    out.clear();
    while (p_ < end_ && *p_ != '"') {
      unsigned char c = static_cast<unsigned char>(*p_);
      if (c < 0x20) return fail("control character in string");
      if (c == '\\') {
        p_++;
        if (p_ >= end_) return fail("bad escape");
        switch (*p_) {
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/': out.push_back('/'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'u': {
            if (end_ - p_ < 5) return fail("bad \\u escape");
            uint32_t cp = 0;
            for (int i = 1; i <= 4; i++) {
              char h = p_[i];
              cp <<= 4;
              if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
              else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
              else return fail("bad \\u escape");
            }
            p_ += 4;
            append_utf8(out, cp);  // surrogate pairs are not recombined (BMP only); acceptable for labels
            break;
          }
          default: return fail("bad escape");
        }
        p_++;
      } else {
        out.push_back(static_cast<char>(c));
        p_++;
      }
      if (out.size() > max_len) return fail("string too long");
    }
    if (p_ >= end_) return fail("unterminated string");
    p_++;
    return true;
  }

  bool read_number(double &out) {
    skip_ws();
    if (!ok()) return false;
    if (p_ >= end_) return fail("expected number");
    const char *s = p_;
    if (*p_ == '-') p_++;
    if (p_ >= end_ || !(*p_ >= '0' && *p_ <= '9')) return fail("expected number");
    if (*p_ == '0' && p_ + 1 < end_ && p_[1] >= '0' && p_[1] <= '9') return fail("leading zero");
    while (p_ < end_ && *p_ >= '0' && *p_ <= '9') p_++;
    if (p_ < end_ && *p_ == '.') {
      p_++;
      if (p_ >= end_ || !(*p_ >= '0' && *p_ <= '9')) return fail("bad fraction");
      while (p_ < end_ && *p_ >= '0' && *p_ <= '9') p_++;
    }
    if (p_ < end_ && (*p_ == 'e' || *p_ == 'E')) {
      p_++;
      if (p_ < end_ && (*p_ == '+' || *p_ == '-')) p_++;
      if (p_ >= end_ || !(*p_ >= '0' && *p_ <= '9')) return fail("bad exponent");
      while (p_ < end_ && *p_ >= '0' && *p_ <= '9') p_++;
    }
    size_t n = static_cast<size_t>(p_ - s);
    if (n > 40) return fail("number too long");
    char buf[48];
    memcpy(buf, s, n);
    buf[n] = 0;
    out = strtod(buf, nullptr);
    if (!std::isfinite(out)) return fail("number out of range");
    return true;
  }

  bool read_bool(bool &out) {
    skip_ws();
    if (!ok()) return false;
    if (match("true")) { out = true; return true; }
    if (match("false")) { out = false; return true; }
    return fail("expected boolean");
  }

  bool read_null() {
    skip_ws();
    if (!ok()) return false;
    if (match("null")) return true;
    return fail("expected null");
  }

  // Skip any value (recursively, depth-limited).
  bool skip_value() {
    switch (peek()) {
      case JType::kNull: return read_null();
      case JType::kBool: { bool b; return read_bool(b); }
      case JType::kNumber: { double d; return read_number(d); }
      case JType::kString: { std::string s; return read_string(s, 1 << 16); }
      case JType::kObject: {
        if (!enter_object()) return false;
        std::string k;
        while (next_member(k)) {
          if (!skip_value()) return false;
        }
        return ok();
      }
      case JType::kArray: {
        if (!enter_array()) return false;
        while (next_element()) {
          if (!skip_value()) return false;
        }
        return ok();
      }
      default: return fail("unexpected token");
    }
  }

  // After the top-level value only whitespace may remain.
  bool finish() {
    skip_ws();
    if (!ok()) return false;
    if (p_ != end_) return fail("trailing data after JSON value");
    return true;
  }

  bool fail(const char *msg) {
    if (err_.empty()) err_ = msg;
    return false;
  }

 private:
  // Tiny stack of "first element" flags (one bit per depth level).
  struct FirstStack {
    uint32_t bits = 0;
    int n = 0;
    void push() { bits = (bits << 1) | 1u; n++; }
    bool top() const { return (bits & 1u) != 0; }
    void set_not_first() { bits &= ~1u; }
    void pop_back_() { bits >>= 1; n--; }
  };

  bool enter(char open) {
    skip_ws();
    if (!ok()) return false;
    if (p_ >= end_ || *p_ != open) return fail(open == '{' ? "expected object" : "expected array");
    if (depth_ >= kJsonMaxDepth) return fail("nesting too deep");
    p_++;
    depth_++;
    first_.push();
    return true;
  }

  void skip_ws() {
    while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) p_++;
  }

  bool match(const char *lit) {
    size_t n = strlen(lit);
    if (static_cast<size_t>(end_ - p_) < n || memcmp(p_, lit, n) != 0) return false;
    p_ += n;
    return true;
  }

  static void append_utf8(std::string &out, uint32_t cp) {
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }

  const char *p_;
  const char *end_;
  int depth_ = 0;
  FirstStack first_;
  std::string err_;
};

// ---------------------------------------------------------------------------------------------
// Writer: builds compact JSON into a std::string.
class JsonWriter {
 public:
  explicit JsonWriter(std::string &out) : out_(out) {}

  JsonWriter &begin_object() { sep(); out_.push_back('{'); need_comma_ = false; return *this; }
  JsonWriter &end_object() { out_.push_back('}'); need_comma_ = true; return *this; }
  JsonWriter &begin_array() { sep(); out_.push_back('['); need_comma_ = false; return *this; }
  JsonWriter &end_array() { out_.push_back(']'); need_comma_ = true; return *this; }

  JsonWriter &key(const char *k) {
    sep();
    write_string(k);
    out_.push_back(':');
    need_comma_ = false;
    return *this;
  }

  JsonWriter &str(const std::string &v) { sep(); write_string(v.c_str()); need_comma_ = true; return *this; }
  JsonWriter &str(const char *v) { sep(); write_string(v); need_comma_ = true; return *this; }
  JsonWriter &boolean(bool v) { sep(); out_ += v ? "true" : "false"; need_comma_ = true; return *this; }
  JsonWriter &null() { sep(); out_ += "null"; need_comma_ = true; return *this; }
  JsonWriter &i64(int64_t v) {
    sep();
    char b[24];
    snprintf(b, sizeof b, "%lld", static_cast<long long>(v));
    out_ += b;
    need_comma_ = true;
    return *this;
  }
  JsonWriter &u32(uint32_t v) { return i64(static_cast<int64_t>(v)); }
  // Non-finite doubles are emitted as null (JSON has no NaN/Inf).
  JsonWriter &num(double v) {
    sep();
    if (!std::isfinite(v)) {
      out_ += "null";
    } else {
      char b[40];
      if (v == std::floor(v) && std::fabs(v) < 1e15) snprintf(b, sizeof b, "%.0f", v);
      else snprintf(b, sizeof b, "%.9g", v);
      out_ += b;
    }
    need_comma_ = true;
    return *this;
  }

  JsonWriter &kv(const char *k, const std::string &v) { return key(k).str(v); }
  JsonWriter &kv(const char *k, const char *v) { return key(k).str(v); }
  JsonWriter &kv_bool(const char *k, bool v) { return key(k).boolean(v); }
  JsonWriter &kv_num(const char *k, double v) { return key(k).num(v); }
  JsonWriter &kv_i64(const char *k, int64_t v) { return key(k).i64(v); }

 private:
  void sep() {
    if (need_comma_) out_.push_back(',');
    need_comma_ = false;
  }
  void write_string(const char *s) {
    out_.push_back('"');
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; p++) {
      switch (*p) {
        case '"': out_ += "\\\""; break;
        case '\\': out_ += "\\\\"; break;
        case '\n': out_ += "\\n"; break;
        case '\r': out_ += "\\r"; break;
        case '\t': out_ += "\\t"; break;
        default:
          if (*p < 0x20) {
            char b[8];
            snprintf(b, sizeof b, "\\u%04x", *p);
            out_ += b;
          } else {
            out_.push_back(static_cast<char>(*p));
          }
      }
    }
    out_.push_back('"');
  }

  std::string &out_;
  bool need_comma_ = false;
};

inline uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (~(crc & 1u) + 1u));
  }
  return ~crc;
}
inline uint32_t crc32(const uint8_t *data, size_t len) { return crc32_update(0, data, len); }
inline uint32_t crc32(const std::string &s) { return crc32(reinterpret_cast<const uint8_t *>(s.data()), s.size()); }

}  // namespace obd2core
