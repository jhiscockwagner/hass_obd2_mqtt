// OBD polling engine: schedules read-only diagnostic requests, drives ISO-TP, decodes responses.
//
// Single-threaded and hardware independent.  The ESPHome component feeds CAN frames in via
// on_can_frame() and calls loop(); transmission and time are provided through EngineHooks.
// This is deliberately conservative: one request in flight at a time, minimum gap between
// requests, exponential back-off on silence and long back-off on "not supported" answers.
#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core_isotp.h"
#include "core_obd_protocol.h"
#include "core_pid_config.h"
#include "core_signal_decoder.h"

namespace obd2core {

struct EngineHooks {
  virtual ~EngineHooks() = default;
  virtual bool can_send(uint32_t id, bool ext, const uint8_t *data, uint8_t len) = 0;
  virtual uint32_t millis() = 0;
};

struct EngineTuning {
  uint32_t response_timeout_ms = 300;    // first response frame (ISO 15765-4 P2 is far lower)
  uint32_t pending_timeout_ms = 5000;    // after NRC 0x78 responsePending
  uint32_t cf_timeout_ms = 1000;         // between consecutive frames (N_Cr)
  uint32_t min_gap_ms = 25;              // gap between the end of one request and the next
  uint32_t disconnected_gap_ms = 2000;   // throttle while the vehicle is silent
  uint32_t connected_window_ms = 10000;  // a response within this window = "connected"
  uint32_t unsupported_backoff_ms = 600000;
  uint32_t max_backoff_ms = 120000;
  uint8_t max_pending = 5;
};

struct PidState {
  bool has_value = false;
  bool valid = false;        // last decode produced a usable value
  double value = NAN;
  bool has_text = false;
  std::string text;
  uint32_t ts_ms = 0;        // millis() of last update
  uint32_t seq = 0;          // incremented on every update
  uint32_t ok_count = 0, error_count = 0;
  std::string error;         // last error for this signal's request
};

struct GroupStats {
  uint32_t requests = 0, ok = 0, timeouts = 0, negative = 0, malformed = 0;
  uint8_t last_nrc = 0;
  uint32_t last_ok_ms = 0;
  bool ever_ok = false;
  std::string last_error;
};

struct LogEntry {
  uint32_t ms;
  std::string text;
};

enum class AddrMode : uint8_t { kUnknown, k11Bit, k29Bit };

class Engine {
 public:
  explicit Engine(EngineHooks *hooks, EngineTuning t = EngineTuning()) : hooks_(hooks), tune_(t), rx_(512) {}

  // --- configuration ------------------------------------------------------------------------
  // Rebuilds request groups from the enabled PIDs of `cfg`.  `cfg` must outlive its use.
  void set_config(const Config *cfg) {
    cfg_ = cfg;
    rebuild();
  }

  // keep_states: retain samples of PIDs that stay enabled (selection toggles); otherwise reset all.
  void rebuild(bool keep_states = false) {
    // Abort anything in flight that refers to old groups.
    if (state_ == State::kWaiting && !adhoc_active_) state_ = State::kIdle;
    groups_.clear();
    size_t n = cfg_ ? cfg_->pids.size() : 0;
    if (!keep_states || states_.size() != n) states_.assign(n, PidState());
    else
      for (size_t i = 0; i < n; i++)
        if (!cfg_->pids[i].enabled) states_[i] = PidState();
    if (!cfg_) return;
    uint32_t now = hooks_->millis();
    for (size_t i = 0; i < cfg_->pids.size(); i++) {
      const PidDef &p = cfg_->pids[i];
      if (!p.enabled) continue;
      if (!is_service_allowed(p.service)) continue;  // defence in depth (validated earlier too)
      Group *g = nullptr;
      for (auto &x : groups_) {
        if (x.tx == p.tx && x.rx == p.rx && x.ext == p.extended_id && x.ext_addr == p.ext_addr &&
            x.service == p.service && x.pid == p.pid) {
          g = &x;
          break;
        }
      }
      if (!g) {
        groups_.emplace_back();
        g = &groups_.back();
        g->tx = p.tx; g->rx = p.rx; g->ext = p.extended_id; g->ext_addr = p.ext_addr;
        g->service = p.service; g->pid = p.pid;
        g->interval_ms = static_cast<uint32_t>(p.interval_s * 1000.0);
        // Stagger first requests so a fresh start does not burst.
        g->next_due_ms = now + 50u * static_cast<uint32_t>(groups_.size());
      }
      g->pids.push_back(i);
      g->interval_ms = std::min(g->interval_ms, static_cast<uint32_t>(p.interval_s * 1000.0));
    }
  }

  // --- CAN receive path -------------------------------------------------------------------
  void on_can_frame(uint32_t id, bool ext, const uint8_t *d, uint8_t len) {
    frames_rx_++;
    if (state_ != State::kWaiting) return;
    uint32_t now = hooks_->millis();
    if (adhoc_active_) {
      if (!adhoc_accepts(id, ext)) return;
      if (adhoc_responder_ == 0 && !adhoc_responder_set_) {
        adhoc_responder_ = id;
        adhoc_responder_set_ = true;
      } else if (id != adhoc_responder_) {
        return;  // lock onto the first responder
      }
      handle_isotp(d, len, now, false, 0, false);
      return;
    }
    Group &g = groups_[cur_group_];
    if (id != g.rx || ext != g.ext) return;
    handle_isotp(d, len, now, g.ext_addr >= 0, g.ext_addr, true);
  }

  // --- main loop --------------------------------------------------------------------------
  void loop() {
    uint32_t now = hooks_->millis();
    if (state_ == State::kWaiting) {
      if (static_cast<int32_t>(now - deadline_ms_) >= 0) on_timeout(now);
      return;
    }
    if (static_cast<int32_t>(now - next_tx_allowed_ms_) < 0) return;

    // Detection / VIN take priority over regular polling when needed.
    if (!connected(now) || vin_.empty() || link_stale(now)) {
      if (maybe_start_adhoc(now)) return;
    }
    start_next_group(now);
  }

  // --- status ------------------------------------------------------------------------------
  bool connected(uint32_t now) const { return ever_ok_ && static_cast<uint32_t>(now - last_ok_ms_) < tune_.connected_window_ms; }
  bool connected() const { return connected(hooks_->millis()); }
  AddrMode addr_mode() const { return addr_mode_; }
  const std::string &vin() const { return vin_; }
  void set_vin(const std::string &v) { vin_ = v; }
  const std::vector<PidState> &states() const { return states_; }
  size_t group_count() const { return groups_.size(); }
  const GroupStats *group_stats_for_pid(size_t pid_index) const {
    for (auto &g : groups_)
      for (size_t i : g.pids)
        if (i == pid_index) return &g.stats;
    return nullptr;
  }
  uint32_t frames_rx() const { return frames_rx_; }
  uint32_t frames_tx() const { return frames_tx_; }
  uint32_t tx_failures() const { return tx_failures_; }
  uint32_t last_ok_ms() const { return last_ok_ms_; }
  bool ever_ok() const { return ever_ok_; }
  const std::vector<LogEntry> &log() const { return log_; }
  const std::vector<uint32_t> &responders() const { return responders_; }
  const std::vector<uint8_t> &supported_pid_bitmap() const { return supported_bitmap_; }
  void notify_bus_event(const char *text) { push_log(hooks_->millis(), text); }
  // Force a fresh vehicle probe (e.g. REST POST /vin/read).
  void request_vin_refresh() { vin_.clear(); vin_failures_ = 0; next_vin_ms_ = 0; }

 private:
  enum class State : uint8_t { kIdle, kWaiting };
  enum class AdhocKind : uint8_t { kProbe, kVin };

  struct Group {
    uint32_t tx = 0, rx = 0;
    bool ext = false;
    int ext_addr = -1;
    uint8_t service = 0;
    std::vector<uint8_t> pid;
    std::vector<size_t> pids;
    uint32_t interval_ms = 10000;
    uint32_t next_due_ms = 0;
    uint32_t consecutive_failures = 0;
    GroupStats stats;
  };

  // -- scheduling ---------------------------------------------------------------------------
  void start_next_group(uint32_t now) {
    Group *best = nullptr;
    size_t best_i = 0;
    for (size_t i = 0; i < groups_.size(); i++) {
      Group &g = groups_[i];
      if (static_cast<int32_t>(now - g.next_due_ms) < 0) continue;
      if (!best || static_cast<int32_t>(g.next_due_ms - best->next_due_ms) < 0) {
        best = &g;
        best_i = i;
      }
    }
    if (!best) return;
    std::vector<uint8_t> payload;
    payload.push_back(best->service);
    payload.insert(payload.end(), best->pid.begin(), best->pid.end());
    if (!is_service_allowed(payload[0])) {  // hard deny at the last line of defence
      best->next_due_ms = now + tune_.unsupported_backoff_ms;
      return;
    }
    IsoTpFrame f;
    if (!isotp_build_single(payload.data(), payload.size(), best->ext_addr, f)) {
      best->next_due_ms = now + tune_.unsupported_backoff_ms;
      return;
    }
    best->stats.requests++;
    best->next_due_ms = now + best->interval_ms;  // provisional; refined on result
    if (!hooks_->can_send(best->tx, best->ext, f.data, f.len)) {
      tx_failures_++;
      best->stats.last_error = "CAN transmit failed";
      push_log(now, "tx failed id=" + to_hex_id(best->tx, best->ext));
      next_tx_allowed_ms_ = now + effective_gap(now);
      note_failure(*best, now, false);
      return;
    }
    frames_tx_++;
    cur_group_ = best_i;
    adhoc_active_ = false;
    rx_.reset();
    pending_count_ = 0;
    state_ = State::kWaiting;
    deadline_ms_ = now + tune_.response_timeout_ms;
  }

  // No traffic confirmed the link for half the "connected" window: send a cheap keep-alive probe.
  bool link_stale(uint32_t now) const {
    return static_cast<uint32_t>(now - last_ok_ms_) > tune_.connected_window_ms / 2;
  }

  uint32_t effective_gap(uint32_t now) const {
    return connected(now) || !ever_failed_streak() ? tune_.min_gap_ms : tune_.disconnected_gap_ms;
  }
  bool ever_failed_streak() const { return global_failures_ >= 3; }

  void note_failure(Group &g, uint32_t now, bool unsupported) {
    g.consecutive_failures++;
    if (unsupported) {
      g.next_due_ms = now + std::max(tune_.unsupported_backoff_ms, g.interval_ms);
      return;
    }
    uint32_t shift = std::min<uint32_t>(g.consecutive_failures, 6);
    uint64_t delay = static_cast<uint64_t>(g.interval_ms) << shift;
    if (delay > tune_.max_backoff_ms) delay = std::max<uint32_t>(tune_.max_backoff_ms, g.interval_ms);
    g.next_due_ms = now + static_cast<uint32_t>(delay);
  }

  // -- response handling --------------------------------------------------------------------
  void handle_isotp(const uint8_t *d, uint8_t len, uint32_t now, bool ext_addr, int ext_byte, bool is_group) {
    RxStatus st = rx_.on_frame(d, len, ext_addr);
    switch (st) {
      case RxStatus::kIgnored:
        return;
      case RxStatus::kNeedMore:
        deadline_ms_ = now + tune_.cf_timeout_ms;
        return;
      case RxStatus::kSendFlowControl: {
        IsoTpFrame fc;
        isotp_build_flow_control(is_group ? ext_byte : -1, fc);
        uint32_t id = is_group ? groups_[cur_group_].tx : flow_control_id();
        bool ext = is_group ? groups_[cur_group_].ext : adhoc_ext_;
        if (!hooks_->can_send(id, ext, fc.data, fc.len)) tx_failures_++;
        else frames_tx_++;
        deadline_ms_ = now + tune_.cf_timeout_ms;
        return;
      }
      case RxStatus::kError:
        finish_malformed(now, rx_.overflowed() ? "response too large" : "ISO-TP protocol error");
        return;
      case RxStatus::kComplete:
        break;
    }
    const std::vector<uint8_t> &pl = rx_.payload();
    if (adhoc_active_) {
      handle_adhoc_payload(pl, now);
      return;
    }
    Group &g = groups_[cur_group_];
    Response r = parse_response(pl.data(), pl.size(), g.service, g.pid);
    switch (r.kind) {
      case RespKind::kPending:
        if (++pending_count_ > tune_.max_pending) {
          finish_failure(g, now, "too many responsePending", false, 0x78);
        } else {
          rx_.reset();
          deadline_ms_ = now + tune_.pending_timeout_ms;
        }
        return;
      case RespKind::kNegative:
        finish_failure(g, now, std::string("negative response: ") + nrc_name(r.nrc), nrc_is_unsupported(r.nrc), r.nrc);
        return;
      case RespKind::kMalformed:
        finish_malformed(now, "unexpected/malformed response");
        return;
      case RespKind::kPositive:
        break;
    }
    // Decode every signal that shares this request.
    g.stats.ok++;
    g.stats.ever_ok = true;
    g.stats.last_ok_ms = now;
    g.stats.last_error.clear();
    g.consecutive_failures = 0;
    g.next_due_ms = now + g.interval_ms;
    for (size_t idx : g.pids) {
      const PidDef &p = cfg_->pids[idx];
      PidState &s = states_[idx];
      Decoded dec = decode_signal(p, r.data, r.data_len);
      s.seq++;
      s.ts_ms = now;
      s.error.clear();
      if (dec.valid) {
        s.has_value = true;
        s.valid = true;
        s.value = dec.value;
        s.has_text = dec.has_text;
        s.text = dec.text;
        s.ok_count++;
      } else {
        s.valid = false;
        s.error_count++;
        // Distinguish "payload too short for this field" from a null sentinel.
        s.error = (static_cast<uint64_t>(p.bit_start) + p.bit_len > static_cast<uint64_t>(r.data_len) * 8)
                      ? "response too short"
                      : "no data (null value)";
        s.value = NAN;
        s.has_text = false;
        s.text.clear();
      }
    }
    mark_ok(now);
    state_ = State::kIdle;
    next_tx_allowed_ms_ = now + tune_.min_gap_ms;
  }

  void mark_ok(uint32_t now) {
    ever_ok_ = true;
    last_ok_ms_ = now;
    global_failures_ = 0;
  }

  void finish_failure(Group &g, uint32_t now, const std::string &msg, bool unsupported, uint8_t nrc) {
    g.stats.negative++;
    g.stats.last_nrc = nrc;
    g.stats.last_error = msg;
    for (size_t idx : g.pids) {
      states_[idx].error = msg;
      states_[idx].error_count++;
    }
    push_log(now, to_hex_id(g.tx, g.ext) + " svc " + to_hex(&g.service, 1) + " pid " + to_hex(g.pid) + ": " + msg);
    // A negative response proves the ECU is alive.
    mark_ok(now);
    note_failure(g, now, unsupported);
    state_ = State::kIdle;
    next_tx_allowed_ms_ = now + tune_.min_gap_ms;
  }

  void finish_malformed(uint32_t now, const char *msg) {
    if (adhoc_active_) {
      push_log(now, std::string("adhoc: ") + msg);
      adhoc_failed(now);
    } else {
      Group &g = groups_[cur_group_];
      g.stats.malformed++;
      g.stats.last_error = msg;
      for (size_t idx : g.pids) states_[idx].error = msg;
      push_log(now, to_hex_id(g.tx, g.ext) + ": " + msg);
      note_failure(g, now, false);
    }
    state_ = State::kIdle;
    next_tx_allowed_ms_ = now + tune_.min_gap_ms;
  }

  void on_timeout(uint32_t now) {
    if (adhoc_active_) {
      adhoc_failed(now);
      state_ = State::kIdle;
      next_tx_allowed_ms_ = now + effective_gap(now);
      return;
    }
    Group &g = groups_[cur_group_];
    g.stats.timeouts++;
    g.stats.last_error = "timeout";
    for (size_t idx : g.pids) {
      states_[idx].error = "timeout";
      states_[idx].error_count++;
    }
    global_failures_++;
    if (global_failures_ <= 3 || global_failures_ % 20 == 0)
      push_log(now, to_hex_id(g.tx, g.ext) + " svc " + to_hex(&g.service, 1) + " pid " + to_hex(g.pid) + ": timeout");
    note_failure(g, now, false);
    state_ = State::kIdle;
    next_tx_allowed_ms_ = now + effective_gap(now);
  }

  // -- ad-hoc requests: bus probe and VIN ----------------------------------------------------
  bool maybe_start_adhoc(uint32_t now) {
    bool want_probe = (!connected(now) || link_stale(now)) && static_cast<int32_t>(now - next_probe_ms_) >= 0;
    bool want_vin = !want_probe && connected(now) && vin_.empty() && vin_failures_ < 3 &&
                    static_cast<int32_t>(now - next_vin_ms_) >= 0;
    if (!want_probe && !want_vin) return false;
    if (want_probe) {
      adhoc_kind_ = AdhocKind::kProbe;
      // Alternate 11-bit / 29-bit functional addressing while searching.
      adhoc_ext_ = (addr_mode_ == AddrMode::k29Bit) ? true : (probe_toggle_ ? true : false);
      if (addr_mode_ == AddrMode::kUnknown) probe_toggle_ = !probe_toggle_;
    } else {
      adhoc_kind_ = AdhocKind::kVin;
      adhoc_ext_ = (addr_mode_ == AddrMode::k29Bit);
    }
    uint8_t payload[2];
    size_t n;
    if (adhoc_kind_ == AdhocKind::kProbe) { payload[0] = 0x01; payload[1] = 0x00; n = 2; }
    else { payload[0] = 0x09; payload[1] = 0x02; n = 2; }
    IsoTpFrame f;
    isotp_build_single(payload, n, -1, f);
    uint32_t id = adhoc_ext_ ? 0x18DB33F1u : 0x7DFu;
    if (!hooks_->can_send(id, adhoc_ext_, f.data, f.len)) {
      tx_failures_++;
      (want_probe ? next_probe_ms_ : next_vin_ms_) = now + 5000;
      return true;
    }
    frames_tx_++;
    adhoc_active_ = true;
    adhoc_responder_ = 0;
    adhoc_responder_set_ = false;
    rx_.reset();
    pending_count_ = 0;
    state_ = State::kWaiting;
    deadline_ms_ = now + (adhoc_kind_ == AdhocKind::kVin ? 1000 : tune_.response_timeout_ms + 200);
    return true;
  }

  bool adhoc_accepts(uint32_t id, bool ext) const {
    if (ext != adhoc_ext_) return false;
    if (!ext) return id >= 0x7E8 && id <= 0x7EF;
    return (id & 0xFFFFFF00u) == 0x18DAF100u;
  }

  uint32_t flow_control_id() const {
    if (!adhoc_ext_) return adhoc_responder_ - 8;  // 7E8 -> 7E0
    uint32_t src = adhoc_responder_ & 0xFF;        // 18DAF1xx -> 18DAxxF1
    return 0x18DA0000u | (src << 8) | 0xF1u;
  }

  void handle_adhoc_payload(const std::vector<uint8_t> &pl, uint32_t now) {
    uint8_t svc = adhoc_kind_ == AdhocKind::kVin ? 0x09 : 0x01;
    std::vector<uint8_t> pid{adhoc_kind_ == AdhocKind::kVin ? uint8_t(0x02) : uint8_t(0x00)};
    Response r = parse_response(pl.data(), pl.size(), svc, pid);
    if (r.kind == RespKind::kPending) {
      if (++pending_count_ <= tune_.max_pending) {
        rx_.reset();
        deadline_ms_ = now + tune_.pending_timeout_ms;
        return;
      }
      adhoc_failed(now);
      state_ = State::kIdle;
      return;
    }
    if (r.kind != RespKind::kPositive) {
      push_log(now, std::string("adhoc: ") + (r.kind == RespKind::kNegative ? nrc_name(r.nrc) : "malformed response"));
      // A negative response still proves a live ECU for probes.
      if (r.kind == RespKind::kNegative && adhoc_kind_ == AdhocKind::kProbe) adhoc_probe_success(now);
      else adhoc_failed(now);
      state_ = State::kIdle;
      next_tx_allowed_ms_ = now + tune_.min_gap_ms;
      return;
    }
    if (adhoc_kind_ == AdhocKind::kProbe) {
      supported_bitmap_.assign(r.data, r.data + std::min<size_t>(r.data_len, 4));
      adhoc_probe_success(now);
    } else {
      std::string v = extract_vin(r.data, r.data_len);
      if (v.empty()) {
        push_log(now, "VIN response not plausible");
        adhoc_failed(now);
      } else {
        vin_ = v;
        vin_failures_ = 0;
        mark_ok(now);
        push_log(now, "VIN read: " + v);
      }
    }
    state_ = State::kIdle;
    next_tx_allowed_ms_ = now + tune_.min_gap_ms;
  }

  void adhoc_probe_success(uint32_t now) {
    addr_mode_ = adhoc_ext_ ? AddrMode::k29Bit : AddrMode::k11Bit;
    mark_ok(now);
    if (std::find(responders_.begin(), responders_.end(), adhoc_responder_) == responders_.end() && responders_.size() < 8)
      responders_.push_back(adhoc_responder_);
    probe_failures_ = 0;
    next_probe_ms_ = now + 1000;
    push_log(now, std::string("OBD connection detected (") + (adhoc_ext_ ? "29-bit" : "11-bit") + " addressing)");
  }

  void adhoc_failed(uint32_t now) {
    if (adhoc_kind_ == AdhocKind::kVin) {
      vin_failures_++;
      next_vin_ms_ = now + 30000;
    } else {
      probe_failures_++;
      uint32_t d = std::min<uint32_t>(2000u << std::min<uint32_t>(probe_failures_, 4), 30000u);
      next_probe_ms_ = now + d;
    }
    adhoc_active_ = false;
  }

  void push_log(uint32_t now, const std::string &t) {
    if (log_.size() >= kLogCap) log_.erase(log_.begin());
    log_.push_back({now, t});
  }

  static constexpr size_t kLogCap = 40;

  EngineHooks *hooks_;
  EngineTuning tune_;
  const Config *cfg_ = nullptr;
  std::vector<Group> groups_;
  std::vector<PidState> states_;
  IsoTpReceiver rx_;
  State state_ = State::kIdle;
  size_t cur_group_ = 0;
  uint32_t deadline_ms_ = 0;
  uint32_t next_tx_allowed_ms_ = 0;
  uint8_t pending_count_ = 0;
  uint32_t frames_rx_ = 0, frames_tx_ = 0, tx_failures_ = 0;
  uint32_t global_failures_ = 0;
  bool ever_ok_ = false;
  uint32_t last_ok_ms_ = 0;
  std::vector<LogEntry> log_;
  // ad-hoc
  bool adhoc_active_ = false;
  AdhocKind adhoc_kind_ = AdhocKind::kProbe;
  bool adhoc_ext_ = false;
  uint32_t adhoc_responder_ = 0;
  bool adhoc_responder_set_ = false;
  uint32_t next_probe_ms_ = 0;
  uint32_t next_vin_ms_ = 0;
  uint32_t probe_failures_ = 0;
  uint32_t vin_failures_ = 0;
  bool probe_toggle_ = false;
  AddrMode addr_mode_ = AddrMode::kUnknown;
  std::string vin_;
  std::vector<uint32_t> responders_;
  std::vector<uint8_t> supported_bitmap_;
};

}  // namespace obd2core
