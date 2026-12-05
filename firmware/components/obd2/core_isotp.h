// ISO 15765-2 (ISO-TP) framing for OBD diagnostics over classic CAN (8-byte frames).
//
// Scope: transmit single-frame requests (every OBD request we send fits in one frame) and
// reassemble single/multi-frame responses, generating flow-control frames as required.
// Pure C++17, host-testable.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace obd2core {

constexpr uint8_t kPadByte = 0x00;
constexpr uint8_t kFcBlockSize = 0;   // 0 = send all consecutive frames without further FC
constexpr uint8_t kFcStMin = 1;       // ask the ECU for >=1 ms between consecutive frames

struct IsoTpFrame {
  uint8_t data[8];
  uint8_t len = 8;
};

// Build a single-frame request.  `payload` is service + data bytes (max 7, or 6 with ext addr).
inline bool isotp_build_single(const uint8_t *payload, size_t n, int ext_addr, IsoTpFrame &out) {
  size_t off = ext_addr >= 0 ? 1 : 0;
  if (n == 0 || n > 7 - off) return false;
  memset(out.data, kPadByte, 8);
  if (ext_addr >= 0) out.data[0] = static_cast<uint8_t>(ext_addr);
  out.data[off] = static_cast<uint8_t>(n);  // PCI type 0 | length
  memcpy(out.data + off + 1, payload, n);
  out.len = 8;
  return true;
}

inline void isotp_build_flow_control(int ext_addr, IsoTpFrame &out) {
  memset(out.data, kPadByte, 8);
  size_t off = ext_addr >= 0 ? 1 : 0;
  if (ext_addr >= 0) out.data[0] = static_cast<uint8_t>(ext_addr);
  out.data[off] = 0x30;  // FC, ContinueToSend
  out.data[off + 1] = kFcBlockSize;
  out.data[off + 2] = kFcStMin;
  out.len = 8;
}

enum class RxStatus : uint8_t {
  kIgnored,      // frame not relevant (e.g. unexpected consecutive frame, FC from ECU)
  kNeedMore,     // multi-frame message in progress
  kSendFlowControl,  // first frame accepted; caller must transmit a flow-control frame
  kComplete,     // payload() is a full message
  kError,        // protocol violation or overflow; message dropped
};

// Reassembles one incoming message.  Reuse by calling reset().
class IsoTpReceiver {
 public:
  explicit IsoTpReceiver(size_t max_payload = 512) : max_payload_(max_payload) {}

  void reset() {
    buf_.clear();
    expected_ = 0;
    next_sn_ = 0;
    in_progress_ = false;
    overflow_ = false;
  }

  bool in_progress() const { return in_progress_; }
  bool overflowed() const { return overflow_; }
  const std::vector<uint8_t> &payload() const { return buf_; }

  // `ext` = frames carry a leading extended-address byte (skipped, not validated).
  RxStatus on_frame(const uint8_t *d, size_t len, bool ext) {
    size_t off = ext ? 1 : 0;
    if (len < off + 1) return RxStatus::kIgnored;
    uint8_t pci = d[off];
    switch (pci >> 4) {
      case 0x0: {  // single frame
        size_t n = pci & 0x0F;
        if (n == 0 || off + 1 + n > len) {
          reset();
          return RxStatus::kError;
        }
        reset();
        buf_.assign(d + off + 1, d + off + 1 + n);
        return RxStatus::kComplete;
      }
      case 0x1: {  // first frame
        if (len < off + 2) return RxStatus::kError;
        size_t total = (static_cast<size_t>(pci & 0x0F) << 8) | d[off + 1];
        if (total < 8) {  // would have fit in a single frame: invalid
          reset();
          return RxStatus::kError;
        }
        reset();
        if (total > max_payload_) {
          overflow_ = true;
          return RxStatus::kError;
        }
        expected_ = total;
        size_t avail = len - (off + 2);
        buf_.assign(d + off + 2, d + off + 2 + avail);
        if (buf_.size() > expected_) buf_.resize(expected_);
        next_sn_ = 1;
        in_progress_ = true;
        return RxStatus::kSendFlowControl;
      }
      case 0x2: {  // consecutive frame
        if (!in_progress_) return RxStatus::kIgnored;
        uint8_t sn = pci & 0x0F;
        if (sn != next_sn_) {
          reset();
          return RxStatus::kError;
        }
        next_sn_ = (next_sn_ + 1) & 0x0F;
        size_t want = expected_ - buf_.size();
        size_t avail = len - (off + 1);
        size_t take = avail < want ? avail : want;
        buf_.insert(buf_.end(), d + off + 1, d + off + 1 + take);
        if (buf_.size() >= expected_) {
          in_progress_ = false;
          return RxStatus::kComplete;
        }
        return RxStatus::kNeedMore;
      }
      default:  // 0x3 flow control from the ECU (we never send multi-frame requests) / reserved
        return RxStatus::kIgnored;
    }
  }

 private:
  size_t max_payload_;
  std::vector<uint8_t> buf_;
  size_t expected_ = 0;
  uint8_t next_sn_ = 0;
  bool in_progress_ = false;
  bool overflow_ = false;
};

}  // namespace obd2core
