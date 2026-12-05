// Bit-field extraction and value scaling for OBD response payloads.
#pragma once

#include <cmath>
#include <cstdint>
#include <string>

#include "core_pid_config.h"

namespace obd2core {

struct Decoded {
  bool valid = false;     // false: payload too short or value flagged as "null" sentinel
  double value = NAN;
  int64_t raw = 0;        // raw (sign-adjusted) integer before scaling
  bool has_text = false;  // mapped enumeration label present
  std::string text;
};

// Extract `bit_len` bits starting at MSB-first bit index `bit_start`.
// With `little_endian` the extracted bytes are reversed (field must be byte aligned).
inline bool extract_bits(const uint8_t *data, size_t n, uint32_t bit_start, uint32_t bit_len, bool little_endian,
                         uint32_t &raw) {
  if (bit_len < 1 || bit_len > 32) return false;
  if (static_cast<uint64_t>(bit_start) + bit_len > static_cast<uint64_t>(n) * 8) return false;
  if (little_endian) {
    if ((bit_start % 8) || (bit_len % 8)) return false;
    uint32_t v = 0;
    size_t first = bit_start / 8, nbytes = bit_len / 8;
    for (size_t i = 0; i < nbytes; i++) v |= static_cast<uint32_t>(data[first + i]) << (8 * i);
    raw = v;
    return true;
  }
  uint64_t v = 0;
  for (uint32_t i = 0; i < bit_len; i++) {
    uint32_t bit = bit_start + i;
    uint32_t b = (data[bit / 8] >> (7 - (bit % 8))) & 1u;
    v = (v << 1) | b;
  }
  raw = static_cast<uint32_t>(v);
  return true;
}

inline int64_t sign_extend(uint32_t raw, uint32_t bits) {
  if (bits >= 32) return static_cast<int32_t>(raw);
  uint32_t m = 1u << (bits - 1);
  return static_cast<int64_t>((raw ^ m)) - static_cast<int64_t>(m);
}

// Decode a value from the payload that follows the service+pid echo.
inline Decoded decode_signal(const PidDef &p, const uint8_t *data, size_t n) {
  Decoded d;
  uint32_t raw = 0;
  if (!extract_bits(data, n, p.bit_start, p.bit_len, p.little_endian, raw)) return d;
  d.raw = p.is_signed ? sign_extend(raw, p.bit_len) : static_cast<int64_t>(raw);
  double v = (static_cast<double>(d.raw) * p.mul) / p.div + p.add;
  d.value = v;
  if (!p.map.empty()) {
    for (auto &m : p.map) {
      if (m.first == d.raw) {
        d.has_text = true;
        d.text = m.second;
        break;
      }
    }
  }
  // OBDb "nullmin"/"nullmax": scaled values at/beyond the sentinel mean "no data".
  // (Interpretation inferred from published data; see docs/communication_protocol.md.)
  const double eps = 1e-9 + 1e-6 * std::fabs(v);
  if ((p.has_null_max && v >= p.null_max - eps) || (p.has_null_min && v <= p.null_min + eps)) {
    d.valid = false;
    d.value = NAN;
    return d;
  }
  d.valid = std::isfinite(v);
  return d;
}

}  // namespace obd2core
