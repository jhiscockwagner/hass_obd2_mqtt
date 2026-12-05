// Crash-safe persistence of the PID configuration on top of a fixed-size-chunk blob store.
//
// Layout (logical chunk indices; the ESPHome glue maps each index to an ESPPreferenceObject):
//   slot A: header @0,   data @1..kMaxDataChunks
//   slot B: header @100, data @101..
//   selection record @200
// A save writes the data chunks of the *inactive* slot first and its header last.  The header
// carries a generation counter and CRC32s over the header and over the payload, so a power loss
// at any point leaves either the old (still valid) or the new (complete) configuration active.
// Unchanged configurations are not rewritten (flash endurance).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "core_json_util.h"

namespace obd2core {

constexpr size_t kChunkSize = 1920;  // fits in a single NVS page entry run
constexpr uint32_t kMaxDataChunks = 40;
constexpr uint32_t kStoreMagic = 0x4F424443;      // 'OBDC'
constexpr uint32_t kSelectionMagic = 0x4F424453;  // 'OBDS'
constexpr uint16_t kStoreFormatVersion = 1;
constexpr uint32_t kSlotStride = 100;
constexpr uint32_t kSelectionIndex = 200;

// Heap-allocated scratch chunk (keeps task stacks small on the target).
struct Chunk {
  std::vector<uint8_t> v;
  Chunk() : v(kChunkSize) {}
  uint8_t *p() { return v.data(); }
};

struct BlobIO {
  virtual ~BlobIO() = default;
  // `buf` is always exactly kChunkSize bytes.  read() returns false when the chunk was never written.
  virtual bool read(uint32_t index, uint8_t *buf) = 0;
  virtual bool write(uint32_t index, const uint8_t *buf) = 0;
};

class ConfigStore {
 public:
  explicit ConfigStore(BlobIO *io) : io_(io) {}

  enum class LoadStatus : uint8_t { kEmpty, kLoaded, kLoadedFallback };

  // Loads the newest valid configuration text.  `fallback` is set when the newest slot was damaged
  // and an older one was used instead.
  LoadStatus load(std::string &text) {
    Header h[2];
    bool valid[2];
    std::string t[2];
    for (int s = 0; s < 2; s++) valid[s] = read_slot(s, h[s], t[s]);
    int best = -1;
    for (int s = 0; s < 2; s++) {
      if (valid[s] && (best < 0 || h[s].generation > h[best].generation)) best = s;
    }
    // Track state for save().
    bool any_header = header_present(0) || header_present(1);
    if (best < 0) {
      active_slot_ = -1;
      generation_ = 0;
      active_crc_ = 0;
      active_len_ = 0;
      text.clear();
      damaged_ = any_header;
      return LoadStatus::kEmpty;
    }
    active_slot_ = best;
    generation_ = h[best].generation;
    active_crc_ = h[best].crc;
    active_len_ = h[best].length;
    text = t[best];
    // Fallback if the other slot has a *higher* generation header but is invalid (interrupted write).
    int other = 1 - best;
    Header oh;
    bool fb = false;
    if (read_header(other, oh) && !valid[other] && oh.generation > h[best].generation) fb = true;
    damaged_ = fb;
    return fb ? LoadStatus::kLoadedFallback : LoadStatus::kLoaded;
  }

  bool damaged() const { return damaged_; }
  uint32_t generation() const { return generation_; }
  int active_slot() const { return active_slot_; }

  // Persist `text` (canonical config).  `changed` reports whether flash was written.
  bool save(const std::string &text, bool &changed) {
    changed = false;
    if (text.size() > kMaxDataChunks * kChunkSize) return false;
    uint32_t crc = crc32(text);
    if (active_slot_ >= 0 && crc == active_crc_ && text.size() == active_len_) return true;  // unchanged
    int target = active_slot_ == 0 ? 1 : 0;
    uint32_t base = target * kSlotStride;
    size_t n_chunks = (text.size() + kChunkSize - 1) / kChunkSize;
    Chunk buf_c; uint8_t *buf = buf_c.p();
    for (size_t i = 0; i < n_chunks; i++) {
      memset(buf, 0, kChunkSize);
      size_t off = i * kChunkSize;
      size_t n = std::min(kChunkSize, text.size() - off);
      memcpy(buf, text.data() + off, n);
      if (!io_->write(base + 1 + static_cast<uint32_t>(i), buf)) return false;
    }
    // Commit: header last.
    Header h;
    h.generation = generation_ + 1;
    h.length = static_cast<uint32_t>(text.size());
    h.crc = crc;
    h.chunks = static_cast<uint16_t>(n_chunks);
    encode_header(h, target, buf);
    if (!io_->write(base, buf)) return false;
    active_slot_ = target;
    generation_ = h.generation;
    active_crc_ = crc;
    active_len_ = h.length;
    damaged_ = false;
    changed = true;
    return true;
  }

  // --- selection (enabled flags), tied to the definition hash of the active config ----------
  bool load_selection(uint32_t def_hash, std::vector<bool> &enabled) {
    Chunk buf_c; uint8_t *buf = buf_c.p();
    if (!io_->read(kSelectionIndex, buf)) return false;
    if (rd32(buf) != kSelectionMagic) return false;
    uint32_t hash = rd32(buf + 8);
    uint32_t count = rd16(buf + 12);
    if (count > (kChunkSize - 24) * 8) return false;
    size_t bytes = (count + 7) / 8;
    if (16 + bytes + 4 > kChunkSize) return false;
    if (crc32(buf, 16 + bytes) != rd32(buf + 16 + bytes)) return false;
    if (hash != def_hash) return false;
    enabled.assign(count, false);
    for (uint32_t i = 0; i < count; i++) enabled[i] = (buf[16 + i / 8] >> (i % 8)) & 1u;
    return true;
  }

  bool save_selection(uint32_t def_hash, const std::vector<bool> &enabled, bool &changed) {
    changed = false;
    if (enabled.size() > (kChunkSize - 24) * 8) return false;
    Chunk buf_c; uint8_t *buf = buf_c.p();
    memset(buf, 0, kChunkSize);
    wr32(buf, kSelectionMagic);
    wr16(buf + 4, kStoreFormatVersion);
    wr32(buf + 8, def_hash);
    wr16(buf + 12, static_cast<uint16_t>(enabled.size()));
    size_t bytes = (enabled.size() + 7) / 8;
    for (size_t i = 0; i < enabled.size(); i++)
      if (enabled[i]) buf[16 + i / 8] |= static_cast<uint8_t>(1u << (i % 8));
    wr32(buf + 16 + bytes, crc32(buf, 16 + bytes));
    // Skip identical rewrite.
    Chunk cur_c; uint8_t *cur = cur_c.p();
    if (io_->read(kSelectionIndex, cur) && memcmp(cur, buf, 16 + bytes + 4) == 0) return true;
    if (!io_->write(kSelectionIndex, buf)) return false;
    changed = true;
    return true;
  }

 private:
  struct Header {
    uint32_t generation = 0;
    uint32_t length = 0;
    uint32_t crc = 0;
    uint16_t chunks = 0;
  };

  static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }
  static uint16_t rd16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
  static void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
  static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

  static void encode_header(const Header &h, int slot, uint8_t *buf) {
    memset(buf, 0, kChunkSize);
    wr32(buf, kStoreMagic);
    wr16(buf + 4, kStoreFormatVersion);
    buf[6] = static_cast<uint8_t>(slot);
    wr32(buf + 8, h.generation);
    wr32(buf + 12, h.length);
    wr32(buf + 16, h.crc);
    wr16(buf + 20, h.chunks);
    wr32(buf + 24, crc32(buf, 24));
  }

  bool read_header(int slot, Header &h) {
    Chunk buf_c; uint8_t *buf = buf_c.p();
    if (!io_->read(slot * kSlotStride, buf)) return false;
    if (rd32(buf) != kStoreMagic) return false;
    if (rd16(buf + 4) != kStoreFormatVersion) return false;  // unknown on-flash format: ignore
    if (buf[6] != slot) return false;
    if (crc32(buf, 24) != rd32(buf + 24)) return false;
    h.generation = rd32(buf + 8);
    h.length = rd32(buf + 12);
    h.crc = rd32(buf + 16);
    h.chunks = rd16(buf + 20);
    if (h.chunks > kMaxDataChunks || h.length > h.chunks * kChunkSize) return false;
    return true;
  }

  bool header_present(int slot) {
    Chunk buf_c; uint8_t *buf = buf_c.p();
    return io_->read(slot * kSlotStride, buf);
  }

  bool read_slot(int slot, Header &h, std::string &text) {
    if (!read_header(slot, h)) return false;
    text.clear();
    text.reserve(h.length);
    Chunk buf_c; uint8_t *buf = buf_c.p();
    for (uint32_t i = 0; i < h.chunks; i++) {
      if (!io_->read(slot * kSlotStride + 1 + i, buf)) return false;
      size_t off = static_cast<size_t>(i) * kChunkSize;
      size_t n = std::min<size_t>(kChunkSize, h.length - off);
      text.append(reinterpret_cast<const char *>(buf), n);
    }
    return text.size() == h.length && crc32(text) == h.crc;
  }

  BlobIO *io_;
  int active_slot_ = -1;
  uint32_t generation_ = 0;
  uint32_t active_crc_ = 0;
  uint32_t active_len_ = 0;
  bool damaged_ = false;
};

}  // namespace obd2core
