// OBD-II / UDS response interpretation (ISO 15031-5 / ISO 14229 negative-response handling).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core_pid_config.h"

namespace obd2core {

enum class RespKind : uint8_t { kPositive, kNegative, kPending, kMalformed };

struct Response {
  RespKind kind = RespKind::kMalformed;
  uint8_t nrc = 0;                 // negative response code
  const uint8_t *data = nullptr;   // payload after service+pid echo (positive)
  size_t data_len = 0;
};

// Interpret an ISO-TP payload as the response to (service, pid).
inline Response parse_response(const uint8_t *p, size_t n, uint8_t service, const std::vector<uint8_t> &pid) {
  Response r;
  if (n < 1) return r;
  if (p[0] == 0x7F) {
    if (n < 3 || p[1] != service) return r;  // negative response for a different service: malformed for us
    r.nrc = p[2];
    r.kind = (p[2] == 0x78) ? RespKind::kPending : RespKind::kNegative;
    return r;
  }
  if (p[0] != static_cast<uint8_t>(service + 0x40)) return r;
  if (n < 1 + pid.size()) return r;
  for (size_t i = 0; i < pid.size(); i++)
    if (p[1 + i] != pid[i]) return r;
  r.kind = RespKind::kPositive;
  r.data = p + 1 + pid.size();
  r.data_len = n - 1 - pid.size();
  return r;
}

inline const char *nrc_name(uint8_t nrc) {
  switch (nrc) {
    case 0x10: return "generalReject";
    case 0x11: return "serviceNotSupported";
    case 0x12: return "subFunctionNotSupported";
    case 0x13: return "incorrectMessageLength";
    case 0x21: return "busyRepeatRequest";
    case 0x22: return "conditionsNotCorrect";
    case 0x31: return "requestOutOfRange";
    case 0x33: return "securityAccessDenied";
    case 0x78: return "responsePending";
    case 0x7E: return "subFunctionNotSupportedInActiveSession";
    case 0x7F: return "serviceNotSupportedInActiveSession";
    default: return "negativeResponse";
  }
}

// NRCs meaning "this ECU will not answer this request": back off for a long time.
inline bool nrc_is_unsupported(uint8_t nrc) {
  return nrc == 0x11 || nrc == 0x12 || nrc == 0x31 || nrc == 0x33 || nrc == 0x7E || nrc == 0x7F;
}

// Extract a VIN from the data following "49 02".  Accepts the usual leading message-count byte
// and strips NUL padding.  Returns empty string if the result is not a plausible VIN.
inline std::string extract_vin(const uint8_t *d, size_t n) {
  std::string raw;
  for (size_t i = 0; i < n; i++)
    if (d[i] != 0x00) raw.push_back(static_cast<char>(d[i]));
  // Leading message count byte (0x01..0x05) is a control character: drop it.
  while (!raw.empty() && static_cast<unsigned char>(raw[0]) < 0x20) raw.erase(raw.begin());
  if (raw.size() < 17) return std::string();
  if (raw.size() > 17) raw.resize(17);
  for (char c : raw) {
    bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z');
    if (!ok || c == 'I' || c == 'O' || c == 'Q') return std::string();
  }
  return raw;
}

}  // namespace obd2core
