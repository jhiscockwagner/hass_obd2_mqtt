#include <map>

#include "../../firmware/components/obd2/core_config_store.h"
#include "../../firmware/components/obd2/core_engine.h"
#include "../../firmware/components/obd2/core_mqtt_payload.h"
#include "test_framework.h"

using namespace obd2core;

static const char *kGoodConfig = R"({
 "schema_version":1,
 "vehicle":{"vin":"1HGCM82633A004352","make":"Honda","model":"Accord","year":2003,"variant":"","source":"obdb:test","match":"exact"},
 "pids":[
  {"id":"RPM","name":"Engine speed","group":"Engine","tx":"7E0","rx":"7E8","ext":null,"service":"01","pid":"0C",
   "bit_start":0,"bit_len":16,"mul":1,"div":4,"add":0,"signed":false,"unit":"rpm","state_class":"measurement","interval_s":1,"enabled":true},
  {"id":"COOLANT","name":"Coolant temperature","group":"Engine","tx":"7E0","rx":"7E8","service":"01","pid":"05",
   "bit_start":0,"bit_len":8,"add":-40,"unit":"°C","device_class":"temperature","state_class":"measurement","interval_s":5,"enabled":true},
  {"id":"TORQUE","name":"Torque","tx":"7E0","rx":"7E8","service":"01","pid":"05",
   "bit_start":0,"bit_len":8,"mul":2,"signed":true,"interval_s":5,"enabled":false},
  {"id":"GEAR","name":"Gear","tx":"7E0","rx":"7E8","service":"22","pid":"F190",
   "bit_start":0,"bit_len":8,"map":{"1":"P","2":"D"},"interval_s":5,"enabled":true}
 ]})";

static Config parse_ok(const std::string &s) {
  Config c;
  ParseResult r = parse_config(s, c);
  if (!r.ok) for (auto &e : r.errors) printf("   parse error %s %s: %s\n", e.code.c_str(), e.path.c_str(), e.message.c_str());
  CHECK(r.ok);
  return c;
}

// ------------------------------------------------------------------------------- JSON
TEST(json_pull_parses_and_rejects) {
  std::string s = R"({"a":[1,2,{"b":"x\"yé"}],"c":null,"d":true})";
  JsonPull r(s.data(), s.size());
  CHECK(r.skip_value());
  CHECK(r.finish());
  std::string bad = R"({"a":[1,2,})";
  JsonPull r2(bad.data(), bad.size());
  CHECK(!r2.skip_value());
  std::string deep(40, '[');
  JsonPull r3(deep.data(), deep.size());
  CHECK(!r3.skip_value());
  std::string trailing = "{} x";
  JsonPull r4(trailing.data(), trailing.size());
  CHECK(r4.skip_value());
  CHECK(!r4.finish());
}

TEST(json_writer_escapes_and_nan) {
  std::string out;
  JsonWriter w(out);
  w.begin_object().kv("k", "a\"b\n").key("n").num(NAN).key("i").num(12).key("f").num(1.5).end_object();
  CHECK_EQ(out, std::string("{\"k\":\"a\\\"b\\n\",\"n\":null,\"i\":12,\"f\":1.5}"));
}

// ------------------------------------------------------------------------------- config
TEST(config_parses_and_roundtrips) {
  Config c = parse_ok(kGoodConfig);
  CHECK_EQ(c.pids.size(), (size_t)4);
  CHECK_EQ(c.vehicle.make, std::string("Honda"));
  CHECK_EQ(c.pids[0].tx, 0x7E0u);
  CHECK(!c.pids[0].extended_id);
  CHECK_EQ(c.pids[3].service, 0x22);
  CHECK_EQ(c.pids[3].pid.size(), (size_t)2);
  CHECK_EQ(c.pids[3].map.size(), (size_t)2);
  std::string s1 = serialize_config(c);
  Config c2 = parse_ok(s1);
  CHECK_EQ(serialize_config(c2), s1);  // canonical form is a fixed point
  CHECK_EQ(definition_hash(c), definition_hash(c2));
}

TEST(definition_hash_ignores_enabled_flags) {
  Config c = parse_ok(kGoodConfig);
  uint32_t h = definition_hash(c);
  c.pids[0].enabled = false;
  CHECK_EQ(definition_hash(c), h);
  c.pids[0].mul = 2;
  CHECK(definition_hash(c) != h);
}

static std::string with(const std::string &from, const std::string &to) {
  std::string s = kGoodConfig;
  size_t p = s.find(from);
  if (p == std::string::npos) { printf("   (test bug: %s not found)\n", from.c_str()); return s; }
  return s.replace(p, from.size(), to);
}

static bool has_code(const ParseResult &r, const char *code) {
  for (auto &e : r.errors) if (e.code == code) return true;
  return false;
}

TEST(config_rejects_forbidden_services) {
  // Everything outside the read-only whitelist must be refused (clear DTCs, security access, write by id, routines, ...)
  const char *forbidden[] = {"04", "10", "11", "14", "27", "2E", "2F", "31", "34", "36", "3E", "85", "19", "AA"};
  for (const char *svc : forbidden) {
    Config c;
    ParseResult r = parse_config(with("\"service\":\"22\",\"pid\":\"F190\"", std::string("\"service\":\"") + svc + "\",\"pid\":\"F190\""), c);
    CHECK(!r.ok);
    CHECK(has_code(r, err::kForbiddenService));
  }
  for (uint8_t sid = 0; sid < 255; sid++) {
    bool want = sid == 1 || sid == 2 || sid == 9 || sid == 0x21 || sid == 0x22;
    CHECK_EQ(is_service_allowed(sid), want);
  }
}

TEST(config_rejects_invalid_fields) {
  struct Case { std::string from, to; const char *code; };
  std::vector<Case> cases = {
    {"\"schema_version\":1", "\"schema_version\":2", err::kVersion},
    {"\"id\":\"RPM\"", "\"id\":\"bad id!\"", err::kPidInvalid},
    {"\"tx\":\"7E0\",\"rx\":\"7E8\",\"ext\":null", "\"tx\":\"7E00\",\"rx\":\"7E8\",\"ext\":null", err::kPidInvalid},
    {"\"tx\":\"7E0\",\"rx\":\"7E8\",\"ext\":null", "\"tx\":\"800\",\"rx\":\"7E8\",\"ext\":null", err::kPidInvalid},
    {"\"pid\":\"0C\"", "\"pid\":\"0C0D\"", err::kPidInvalid},
    {"\"pid\":\"0C\"", "\"pid\":\"0G\"", err::kPidInvalid},
    {"\"bit_len\":16", "\"bit_len\":0", err::kPidInvalid},
    {"\"bit_len\":16", "\"bit_len\":33", err::kPidInvalid},
    {"\"div\":4", "\"div\":0", err::kPidInvalid},
    {"\"interval_s\":1,", "\"interval_s\":0.01,", err::kPidInvalid},
    {"\"map\":{\"1\":\"P\",\"2\":\"D\"}", "\"map\":{\"x\":\"P\"}", err::kSchema},
  };
  for (auto &c : cases) {
    Config cfg;
    ParseResult r = parse_config(with(c.from, c.to), cfg);
    CHECK(!r.ok);
    if (!has_code(r, c.code)) { printf("   case '%s' -> expected %s\n", c.to.c_str(), c.code); failures()++; }
  }
  Config cfg;
  CHECK(!parse_config("{\"schema_version\":1,\"pids\":[", cfg).ok);   // truncated
  CHECK(!parse_config("[]", cfg).ok);
  CHECK(!parse_config("{\"pids\":[]}", cfg).ok);                          // no schema_version
  CHECK(!parse_config("{\"schema_version\":1}", cfg).ok);                 // no pids
  std::string dup = with("\"id\":\"COOLANT\"", "\"id\":\"RPM\"");
  CHECK(!parse_config(dup, cfg).ok);
}

TEST(config_limits) {
  std::string big(kMaxConfigBytes + 1, ' ');
  Config c;
  ParseResult r = parse_config(big, c);
  CHECK(!r.ok);
  CHECK(has_code(r, err::kTooLarge));
  std::string s = "{\"schema_version\":1,\"pids\":[";
  for (size_t i = 0; i < kMaxPids + 1; i++) {
    if (i) s += ",";
    s += "{\"id\":\"P" + std::to_string(i) + "\",\"name\":\"n\",\"tx\":\"7E0\",\"rx\":\"7E8\",\"service\":\"01\",\"pid\":\"0C\",\"bit_len\":8,\"interval_s\":1}";
  }
  s += "]}";
  r = parse_config(s, c);
  CHECK(!r.ok);
  CHECK(has_code(r, err::kTooLarge));
}

TEST(config_extended_ids_and_ext_addr) {
  std::string s = with("\"tx\":\"7E0\",\"rx\":\"7E8\",\"ext\":null,\"service\":\"01\",\"pid\":\"0C\"",
                       "\"tx\":\"18DA10F1\",\"rx\":\"18DAF110\",\"ext\":\"2A\",\"service\":\"01\",\"pid\":\"0C\"");
  Config c = parse_ok(s);
  CHECK(c.pids[0].extended_id);
  CHECK_EQ(c.pids[0].ext_addr, 0x2A);
  CHECK_EQ(c.pids[0].tx, 0x18DA10F1u);
  // mixed widths are rejected
  Config c2;
  CHECK(!parse_config(with("\"tx\":\"7E0\",\"rx\":\"7E8\",\"ext\":null,\"service\":\"01\",\"pid\":\"0C\"",
                           "\"tx\":\"18DA10F1\",\"rx\":\"7E8\",\"ext\":null,\"service\":\"01\",\"pid\":\"0C\""), c2).ok);
}

TEST(selection_is_preserved_by_id) {
  Config old_cfg = parse_ok(kGoodConfig);
  old_cfg.pids[0].enabled = false;   // user disabled RPM locally
  old_cfg.pids[2].enabled = true;    // user enabled TORQUE locally
  Config fresh = parse_ok(kGoodConfig);
  size_t n = preserve_selection(old_cfg, fresh);
  CHECK_EQ(n, (size_t)4);
  CHECK(!fresh.pids[0].enabled);
  CHECK(fresh.pids[2].enabled);
  CHECK(fresh.pids[1].enabled);
}

// ------------------------------------------------------------------------------- decoder
static PidDef pid_of(uint32_t start, uint32_t len, double mul = 1, double div = 1, double add = 0, bool sgn = false, bool le = false) {
  PidDef p; p.bit_start = start; p.bit_len = len; p.mul = mul; p.div = div; p.add = add; p.is_signed = sgn; p.little_endian = le;
  return p;
}

TEST(decoder_standard_pids) {
  uint8_t rpm[] = {0x1A, 0xF8};   // (0x1AF8)/4 = 1726
  CHECK_NEAR(decode_signal(pid_of(0, 16, 1, 4), rpm, 2).value, 1726.0, 1e-9);
  uint8_t ect[] = {0x7B};         // 123-40 = 83
  CHECK_NEAR(decode_signal(pid_of(0, 8, 1, 1, -40), ect, 1).value, 83.0, 1e-9);
  uint8_t load[] = {0xFF};
  CHECK_NEAR(decode_signal(pid_of(0, 8, 100, 255), load, 1).value, 100.0, 1e-9);
}

TEST(decoder_bit_extraction_and_signed) {
  uint8_t d[] = {0b10110100, 0xFF};
  uint32_t raw;
  CHECK(extract_bits(d, 2, 0, 1, false, raw)); CHECK_EQ(raw, 1u);
  CHECK(extract_bits(d, 2, 1, 7, false, raw)); CHECK_EQ(raw, 0b0110100u);
  CHECK(extract_bits(d, 2, 4, 8, false, raw)); CHECK_EQ(raw, 0b01001111u);
  uint8_t neg[] = {0xFF, 0x38};  // -200 as int16
  Decoded v = decode_signal(pid_of(0, 16, 1, 10, 0, true), neg, 2);
  CHECK(v.valid); CHECK_NEAR(v.value, -20.0, 1e-9);
  CHECK_NEAR(decode_signal(pid_of(0, 16, 1, 10, 0, false), neg, 2).value, 6533.6, 1e-9);  // same bits, unsigned (0xFF38 / 10)
  uint8_t i8[] = {0x80};
  CHECK_NEAR(decode_signal(pid_of(0, 8, 1, 1, 0, true), i8, 1).value, -128.0, 1e-9);
  uint8_t i32[] = {0x80, 0, 0, 0};
  CHECK_NEAR(decode_signal(pid_of(0, 32, 1, 1, 0, true), i32, 4).value, -2147483648.0, 1e-3);
}

TEST(decoder_little_endian_and_short_payload) {
  uint8_t d[] = {0x34, 0x12};
  CHECK_NEAR(decode_signal(pid_of(0, 16, 1, 1, 0, false, true), d, 2).value, 0x1234, 1e-9);
  CHECK(!decode_signal(pid_of(0, 16), d, 1).valid);             // payload too short
  CHECK(!decode_signal(pid_of(8, 16), d, 2).valid);
  uint32_t raw;
  CHECK(!extract_bits(d, 2, 4, 8, true, raw));                   // unaligned LE rejected
  CHECK(!extract_bits(d, 2, 0, 0, false, raw));
  CHECK(!extract_bits(d, 2, 0, 33, false, raw));
}

TEST(decoder_null_sentinels_and_map) {
  PidDef p = pid_of(0, 8, 1, 58, -0.5);
  p.has_null_max = true; p.null_max = 255.0 / 58 - 0.5;
  uint8_t ok[] = {0x80}, nul[] = {0xFF};
  CHECK(decode_signal(p, ok, 1).valid);
  CHECK(!decode_signal(p, nul, 1).valid);
  PidDef q = pid_of(0, 16, 12.207, 10000);
  q.has_null_min = true; q.null_min = 0;
  uint8_t z[] = {0, 0}, v[] = {0x2E, 0xE0};
  CHECK(!decode_signal(q, z, 2).valid);
  CHECK(decode_signal(q, v, 2).valid);
  PidDef m = pid_of(0, 8);
  m.map = {{1, "KM"}, {2, "MI"}};
  uint8_t one[] = {1}, three[] = {3};
  Decoded d1 = decode_signal(m, one, 1);
  CHECK(d1.has_text); CHECK_EQ(d1.text, std::string("KM"));
  CHECK(!decode_signal(m, three, 1).has_text);
}

// ------------------------------------------------------------------------------- ISO-TP
TEST(isotp_single_frame_build_and_parse) {
  uint8_t req[] = {0x01, 0x0C};
  IsoTpFrame f;
  CHECK(isotp_build_single(req, 2, -1, f));
  CHECK_EQ(f.data[0], 0x02); CHECK_EQ(f.data[1], 0x01); CHECK_EQ(f.data[2], 0x0C); CHECK_EQ(f.len, 8);
  CHECK(isotp_build_single(req, 2, 0x2A, f));
  CHECK_EQ(f.data[0], 0x2A); CHECK_EQ(f.data[1], 0x02);
  uint8_t big[7] = {0};
  CHECK(!isotp_build_single(big, 7, 0x2A, f));   // too long with ext addr
  CHECK(isotp_build_single(big, 7, -1, f));
  CHECK(!isotp_build_single(big, 0, -1, f));
  IsoTpReceiver rx;
  uint8_t resp[] = {0x04, 0x41, 0x0C, 0x1A, 0xF8, 0, 0, 0};
  CHECK(rx.on_frame(resp, 8, false) == RxStatus::kComplete);
  CHECK_EQ(rx.payload().size(), (size_t)4);
  CHECK_EQ(rx.payload()[3], 0xF8);
}

TEST(isotp_multi_frame_reassembly) {
  IsoTpReceiver rx;
  // 20 byte payload: FF carries 6, then CF carries 7,7 (+pad)
  uint8_t ff[] = {0x10, 0x14, 1, 2, 3, 4, 5, 6};
  CHECK(rx.on_frame(ff, 8, false) == RxStatus::kSendFlowControl);
  uint8_t cf1[] = {0x21, 7, 8, 9, 10, 11, 12, 13};
  uint8_t cf2[] = {0x22, 14, 15, 16, 17, 18, 19, 20};
  CHECK(rx.on_frame(cf1, 8, false) == RxStatus::kNeedMore);
  CHECK(rx.on_frame(cf2, 8, false) == RxStatus::kComplete);
  CHECK_EQ(rx.payload().size(), (size_t)20);
  for (int i = 0; i < 20; i++) CHECK_EQ(rx.payload()[i], i + 1);
}

TEST(isotp_error_cases) {
  IsoTpReceiver rx(64);
  uint8_t ff[] = {0x10, 0x14, 1, 2, 3, 4, 5, 6};
  CHECK(rx.on_frame(ff, 8, false) == RxStatus::kSendFlowControl);
  uint8_t bad_sn[] = {0x23, 7, 8, 9, 10, 11, 12, 13};  // expected 1
  CHECK(rx.on_frame(bad_sn, 8, false) == RxStatus::kError);
  CHECK(!rx.in_progress());
  uint8_t stray[] = {0x21, 7, 8, 9, 10, 11, 12, 13};
  CHECK(rx.on_frame(stray, 8, false) == RxStatus::kIgnored);   // CF without FF
  uint8_t huge[] = {0x1F, 0xFF, 1, 2, 3, 4, 5, 6};             // 4095 bytes > cap
  CHECK(rx.on_frame(huge, 8, false) == RxStatus::kError);
  CHECK(rx.overflowed());
  uint8_t tiny_ff[] = {0x10, 0x05, 1, 2, 3, 4, 5, 6};          // FF below 8 bytes is illegal
  CHECK(rx.on_frame(tiny_ff, 8, false) == RxStatus::kError);
  uint8_t sf_bad[] = {0x07, 1, 2};                              // claims 7 bytes, 2 present
  CHECK(rx.on_frame(sf_bad, 3, false) == RxStatus::kError);
  uint8_t sf_zero[] = {0x00, 1, 2, 3};
  CHECK(rx.on_frame(sf_zero, 4, false) == RxStatus::kError);
  uint8_t fc[] = {0x30, 0, 0, 0, 0, 0, 0, 0};
  CHECK(rx.on_frame(fc, 8, false) == RxStatus::kIgnored);
}

TEST(isotp_extended_addressing_rx) {
  IsoTpReceiver rx;
  uint8_t sf[] = {0xF1, 0x03, 0x62, 0x10, 0x04, 0, 0, 0};
  CHECK(rx.on_frame(sf, 8, true) == RxStatus::kComplete);
  CHECK_EQ(rx.payload().size(), (size_t)3);
  CHECK_EQ(rx.payload()[0], 0x62);
}

TEST(obd_response_parsing) {
  std::vector<uint8_t> pid{0x0C};
  uint8_t ok[] = {0x41, 0x0C, 0x1A, 0xF8};
  Response r = parse_response(ok, 4, 0x01, pid);
  CHECK(r.kind == RespKind::kPositive); CHECK_EQ(r.data_len, (size_t)2); CHECK_EQ(r.data[0], 0x1A);
  uint8_t wrong_pid[] = {0x41, 0x0D, 0x1A};
  CHECK(parse_response(wrong_pid, 3, 0x01, pid).kind == RespKind::kMalformed);
  uint8_t wrong_svc[] = {0x62, 0x0C, 0x1A};
  CHECK(parse_response(wrong_svc, 3, 0x01, pid).kind == RespKind::kMalformed);
  uint8_t neg[] = {0x7F, 0x01, 0x12};
  Response n = parse_response(neg, 3, 0x01, pid);
  CHECK(n.kind == RespKind::kNegative); CHECK_EQ(n.nrc, 0x12);
  uint8_t pend[] = {0x7F, 0x01, 0x78};
  CHECK(parse_response(pend, 3, 0x01, pid).kind == RespKind::kPending);
  uint8_t neg_other[] = {0x7F, 0x22, 0x31};
  CHECK(parse_response(neg_other, 3, 0x01, pid).kind == RespKind::kMalformed);
  uint8_t shorty[] = {0x41};
  CHECK(parse_response(shorty, 1, 0x01, pid).kind == RespKind::kMalformed);
  CHECK(parse_response(shorty, 0, 0x01, pid).kind == RespKind::kMalformed);
}

TEST(vin_extraction) {
  const char *vin = "1HGCM82633A004352";
  std::vector<uint8_t> d{0x01};
  for (const char *c = vin; *c; c++) d.push_back(*c);
  CHECK_EQ(extract_vin(d.data(), d.size()), std::string(vin));
  std::vector<uint8_t> padded{0x01, 0, 0, 0};
  for (const char *c = vin; *c; c++) padded.push_back(*c);
  CHECK_EQ(extract_vin(padded.data(), padded.size()), std::string(vin));
  std::vector<uint8_t> shorty{0x01, 'A', 'B'};
  CHECK(extract_vin(shorty.data(), shorty.size()).empty());
  std::vector<uint8_t> badchar{0x01};
  for (const char *c = "1HGCM82633A00435O"; *c; c++) badchar.push_back(*c);  // 'O' is never valid in a VIN
  CHECK(extract_vin(badchar.data(), badchar.size()).empty());
}

// ------------------------------------------------------------------------------- engine with simulated ECU
struct SimBus : EngineHooks {
  uint32_t now = 1000;
  std::vector<std::pair<uint32_t, std::vector<uint8_t>>> sent;
  std::function<void(uint32_t, bool, const uint8_t *, uint8_t)> on_send;
  struct InFrame { uint32_t id; bool ext; uint8_t d[8]; };
  std::vector<InFrame> inbox;   // frames "received" after the next loop tick (responses are never synchronous on a real bus)
  void emit(uint32_t id, bool ext, const uint8_t *d) { InFrame f; f.id = id; f.ext = ext; memcpy(f.d, d, 8); inbox.push_back(f); }
  bool fail_tx = false;
  bool can_send(uint32_t id, bool ext, const uint8_t *d, uint8_t len) override {
    if (fail_tx) return false;
    sent.push_back({id, std::vector<uint8_t>(d, d + len)});
    if (on_send) on_send(id, ext, d, len);
    return true;
  }
  uint32_t millis() override { return now; }
};

// Very small ECU model: answers physical requests to 0x7E0 from a table (service+pid -> payload)
struct SimEcu {
  Engine *eng = nullptr;
  SimBus *bus = nullptr;
  std::map<std::string, std::vector<uint8_t>> table;   // key hex(service+pid) -> full response payload
  std::vector<uint8_t> pending_payload;  // multi-frame in flight
  bool silent = false;
  int pending_before_answer = 0;
  uint32_t responses = 0;

  void handle(uint32_t id, bool ext, const uint8_t *d, uint8_t len) {
    if (silent) return;
    (void)ext;
    (void)len;
    if (d[0] == 0x30 && !pending_payload.empty()) {
      send_consecutive();
    } else if ((id == 0x7DF || id == 0x7E0) && (d[0] >> 4) == 0 && d[0] > 0) {
      std::vector<uint8_t> req(d + 1, d + 1 + d[0]);
      respond(req);
    }
  }
  void respond(const std::vector<uint8_t> &req) {
    std::string key = to_hex(req);
    auto it = table.find(key);
    std::vector<uint8_t> payload;
    if (it == table.end()) payload = {0x7F, req[0], 0x31};
    else payload = it->second;
    if (pending_before_answer > 0) {   // ECU first says "responsePending", then answers for real
      pending_before_answer--;
      uint8_t pf[8] = {3, 0x7F, req[0], 0x78, 0, 0, 0, 0};
      bus->emit(0x7E8, false, pf);
    }
    responses++;
    if (payload.size() <= 7) {
      uint8_t f[8] = {0};
      f[0] = static_cast<uint8_t>(payload.size());
      memcpy(f + 1, payload.data(), payload.size());
      bus->emit(0x7E8, false, f);
    } else {
      uint8_t f[8];
      f[0] = 0x10 | ((payload.size() >> 8) & 0xF);
      f[1] = payload.size() & 0xFF;
      memcpy(f + 2, payload.data(), 6);
      pending_payload.assign(payload.begin() + 6, payload.end());
      bus->emit(0x7E8, false, f);
    }
  }
  void send_consecutive() {
    uint8_t sn = 1;
    size_t off = 0;
    while (off < pending_payload.size()) {
      uint8_t f[8] = {0};
      f[0] = 0x20 | (sn & 0xF);
      size_t n = std::min<size_t>(7, pending_payload.size() - off);
      memcpy(f + 1, pending_payload.data() + off, n);
      bus->emit(0x7E8, false, f);
      off += n;
      sn++;
    }
    pending_payload.clear();
  }
};

static void run_for(Engine &e, SimBus &bus, uint32_t ms, uint32_t step = 5) {
  for (uint32_t t = 0; t < ms; t += step) {
    bus.now += step;
    e.loop();
    auto frames = bus.inbox;
    bus.inbox.clear();
    for (auto &f : frames) e.on_can_frame(f.id, f.ext, f.d, 8);
  }
}

struct Rig {
  SimBus bus;
  Config cfg;
  Engine eng;
  SimEcu ecu;
  Rig(const std::string &cfg_text) : cfg(parse_ok(cfg_text)), eng(&bus) {
    ecu.eng = &eng;
    ecu.bus = &bus;
    bus.on_send = [this](uint32_t id, bool ext, const uint8_t *d, uint8_t len) { ecu.handle(id, ext, d, len); };
    ecu.table["010C"] = {0x41, 0x0C, 0x1A, 0xF8};
    ecu.table["0105"] = {0x41, 0x05, 0x7B};
    ecu.table["0100"] = {0x41, 0x00, 0xBE, 0x1F, 0xA8, 0x13};
    ecu.table["22F190"] = {0x62, 0xF1, 0x90, 0x02};
    std::vector<uint8_t> vin{0x49, 0x02, 0x01};
    for (const char *c = "1HGCM82633A004352"; *c; c++) vin.push_back(*c);
    ecu.table["0902"] = vin;
    eng.set_config(&cfg);
  }
};

TEST(engine_vertical_slice_decodes_known_pids) {
  Rig rig(kGoodConfig);
  run_for(rig.eng, rig.bus, 3000);
  const auto &st = rig.eng.states();
  CHECK(st[0].has_value); CHECK(st[0].valid); CHECK_NEAR(st[0].value, 1726.0, 1e-9);
  CHECK(st[1].has_value); CHECK_NEAR(st[1].value, 83.0, 1e-9);
  CHECK(!st[2].has_value);                 // TORQUE disabled -> never polled
  CHECK(st[3].has_text); CHECK_EQ(st[3].text, std::string("D"));
  CHECK(rig.eng.connected());
  CHECK(rig.eng.addr_mode() == AddrMode::k11Bit);
  // PIDs 0105 + 0105(disabled TORQUE shares request) => grouping must dedupe: 3 groups
  CHECK_EQ(rig.eng.group_count(), (size_t)3);
}

TEST(engine_reads_vin_via_multiframe) {
  Rig rig(kGoodConfig);
  run_for(rig.eng, rig.bus, 4000);
  CHECK_EQ(rig.eng.vin(), std::string("1HGCM82633A004352"));
}

TEST(engine_never_transmits_forbidden_services) {
  Rig rig(kGoodConfig);
  run_for(rig.eng, rig.bus, 10000);
  CHECK(rig.bus.sent.size() > 5);
  for (auto &s : rig.bus.sent) {
    const auto &d = s.second;
    if (d[0] <= 7 && d[0] > 0) {
      uint8_t sid = d[1];
      CHECK(is_service_allowed(sid));
    } else {
      CHECK_EQ(d[0], 0x30);  // only flow-control frames otherwise
    }
  }
}

TEST(engine_respects_intervals_and_gap) {
  Rig rig(kGoodConfig);
  run_for(rig.eng, rig.bus, 20000);
  // RPM @1s => ~20 requests in 20 s; coolant @5s => ~4. Never more than one request per min gap.
  const GroupStats *rpm = rig.eng.group_stats_for_pid(0);
  CHECK(rpm != nullptr);
  CHECK(rpm->requests >= 17 && rpm->requests <= 22);
  const GroupStats *cool = rig.eng.group_stats_for_pid(1);
  CHECK(cool->requests >= 3 && cool->requests <= 6);
  uint32_t total = 0;
  for (size_t i = 0; i < rig.cfg.pids.size(); i++) {}
  total = rig.eng.frames_tx();
  CHECK(total < 80);   // low bus load: ~1.5 frames/s plus detection
}

TEST(engine_handles_response_pending) {
  Rig rig(kGoodConfig);
  rig.ecu.pending_before_answer = 2;
  run_for(rig.eng, rig.bus, 3000);
  CHECK(rig.eng.states()[0].has_value || rig.eng.states()[1].has_value);
}

TEST(engine_timeouts_back_off_and_recover) {
  Rig rig(kGoodConfig);
  rig.ecu.silent = true;
  run_for(rig.eng, rig.bus, 30000);
  const GroupStats *g = rig.eng.group_stats_for_pid(0);
  CHECK(g->timeouts >= 1);
  CHECK(g->requests < 15);               // exponential back-off: 30 s of silence must not mean 30 requests
  CHECK(!rig.eng.connected());
  CHECK(!rig.eng.states()[0].has_value);
  CHECK_EQ(rig.eng.states()[0].error, std::string("timeout"));
  rig.ecu.silent = false;                // vehicle wakes up
  run_for(rig.eng, rig.bus, 240000, 20);
  CHECK(rig.eng.states()[0].has_value);
  CHECK(rig.eng.connected());
}

TEST(engine_negative_response_marks_unsupported_with_long_backoff) {
  Rig rig(kGoodConfig);
  rig.ecu.table.erase("22F190");          // ECU now answers requestOutOfRange (0x31)
  run_for(rig.eng, rig.bus, 60000);
  const GroupStats *g = rig.eng.group_stats_for_pid(3);
  CHECK_EQ(g->requests, 1u);              // asked once, then backs off for 10 minutes
  CHECK_EQ(g->last_nrc, 0x31);
  CHECK(!rig.eng.states()[3].has_value);
  CHECK(rig.eng.connected());             // negative response still proves the ECU is alive
}

TEST(engine_malformed_response_is_counted_not_decoded) {
  Rig rig(kGoodConfig);
  rig.ecu.table["010C"] = {0x41, 0x0D, 0x1A, 0xF8};  // wrong pid echo
  run_for(rig.eng, rig.bus, 5000);
  CHECK(!rig.eng.states()[0].has_value);
  CHECK(rig.eng.group_stats_for_pid(0)->malformed >= 1);
  rig.ecu.table["0105"] = {0x41, 0x05};              // positive but missing data byte
  run_for(rig.eng, rig.bus, 8000);
  CHECK(rig.eng.states()[1].valid == false);
  CHECK_EQ(rig.eng.states()[1].error, std::string("response too short"));
}

TEST(engine_tx_failure_does_not_wedge) {
  Rig rig(kGoodConfig);
  rig.bus.fail_tx = true;
  run_for(rig.eng, rig.bus, 5000);
  CHECK(rig.eng.tx_failures() > 0);
  rig.bus.fail_tx = false;
  run_for(rig.eng, rig.bus, 150000, 20);
  CHECK(rig.eng.states()[0].has_value);
}

TEST(engine_rebuild_after_selection_change) {
  Rig rig(kGoodConfig);
  run_for(rig.eng, rig.bus, 2000);
  rig.cfg.pids[0].enabled = false;
  rig.cfg.pids[2].enabled = true;
  rig.eng.rebuild();
  run_for(rig.eng, rig.bus, 8000);
  CHECK(rig.eng.states()[2].has_value);
  CHECK(!rig.eng.states()[0].has_value);   // states reset on rebuild; RPM no longer polled
}

TEST(engine_29bit_detection) {
  Rig rig(kGoodConfig);
  rig.cfg.pids.clear();
  rig.eng.rebuild();
  // ECU only answers 29-bit functional requests
  rig.bus.on_send = [&](uint32_t id, bool ext, const uint8_t *d, uint8_t len) {
    (void)len;
    if (id == 0x18DB33F1 && ext && d[1] == 0x01 && d[2] == 0x00) {
      uint8_t f[8] = {6, 0x41, 0x00, 0xBE, 0x1F, 0xA8, 0x13, 0};
      rig.bus.emit(0x18DAF110, true, f);
    }
  };
  run_for(rig.eng, rig.bus, 20000);
  CHECK(rig.eng.addr_mode() == AddrMode::k29Bit);
  CHECK(rig.eng.connected());
}

// ------------------------------------------------------------------------------- MQTT payloads
TEST(mqtt_payloads_are_valid_json) {
  Rig rig(kGoodConfig);
  run_for(rig.eng, rig.bus, 3000);
  std::string t = build_telemetry_payload("obd2-abc", rig.cfg, rig.eng.states(), rig.bus.now, 1700000000);
  JsonPull r(t.data(), t.size());
  CHECK(r.skip_value()); CHECK(r.finish());
  CHECK(t.find("\"RPM\":{\"value\":1726") != std::string::npos);
  CHECK(t.find("\"text\":\"D\"") != std::string::npos);
  CHECK(t.find("\"TORQUE\"") == std::string::npos);   // disabled PIDs are not published
  CHECK(t.find("\"ts\":1700000000") != std::string::npos);
  std::string t2 = build_telemetry_payload("obd2-abc", rig.cfg, rig.eng.states(), rig.bus.now, 0);
  CHECK(t2.find("\"ts\":null") != std::string::npos);
  StatusInfo si; si.device_id = "obd2-abc"; si.fw_version = "1.0"; si.obd_connected = true; si.obd_mode = "11bit";
  std::string s = build_status_payload(si);
  JsonPull r2(s.data(), s.size());
  CHECK(r2.skip_value()); CHECK(r2.finish());
  std::string v = build_vehicle_payload("obd2-abc", rig.cfg.vehicle, "");
  JsonPull r3(v.data(), v.size());
  CHECK(r3.skip_value());
  CHECK(v.find("\"make\":\"Honda\"") != std::string::npos);
  TopicSet ts = make_topics("obd2/", "dev1");
  CHECK_EQ(ts.availability, std::string("obd2/dev1/availability"));
  CHECK_EQ(ts.telemetry, std::string("obd2/dev1/telemetry"));
  CHECK(valid_topic_prefix("obd2"));
  CHECK(!valid_topic_prefix("a/#"));
  CHECK(!valid_topic_prefix("/abs"));
  CHECK(!valid_topic_prefix(""));
}

TEST(mqtt_telemetry_nan_becomes_null) {
  Config c = parse_ok(kGoodConfig);
  std::vector<PidState> st(c.pids.size());
  st[0].has_value = true; st[0].valid = false; st[0].ts_ms = 10;
  std::string t = build_telemetry_payload("d", c, st, 20, 0);
  CHECK(t.find("\"RPM\":{\"value\":null") != std::string::npos);
}

// ------------------------------------------------------------------------------- persistence
struct MemBlobIO : BlobIO {
  std::map<uint32_t, std::vector<uint8_t>> m;
  int writes = 0;
  int fail_after = -1;       // simulate power loss after N writes
  bool read(uint32_t i, uint8_t *buf) override {
    auto it = m.find(i);
    if (it == m.end()) return false;
    memcpy(buf, it->second.data(), kChunkSize);
    return true;
  }
  bool write(uint32_t i, const uint8_t *buf) override {
    if (fail_after >= 0 && writes >= fail_after) return false;
    m[i].assign(buf, buf + kChunkSize);
    writes++;
    return true;
  }
};

static std::string big_config(int n, int variant = 0) {
  std::string s = "{\"schema_version\":1,\"vehicle\":{\"vin\":\"V\",\"make\":\"M\",\"model\":\"X\",\"year\":2020},\"pids\":[";
  for (int i = 0; i < n; i++) {
    if (i) s += ",";
    s += "{\"id\":\"P" + std::to_string(i) + "\",\"name\":\"Signal number " + std::to_string(i + variant) + " with a long descriptive name\",\"tx\":\"7E0\",\"rx\":\"7E8\",\"service\":\"22\",\"pid\":\"" +
         to_hex(std::vector<uint8_t>{uint8_t(i >> 8), uint8_t(i)}) + "\",\"bit_len\":8,\"interval_s\":5,\"enabled\":true}";
  }
  return s + "]}";
}

TEST(store_roundtrip_multi_chunk) {
  MemBlobIO io;
  ConfigStore st(&io);
  std::string text;
  CHECK(st.load(text) == ConfigStore::LoadStatus::kEmpty);
  Config c = parse_ok(big_config(150));
  std::string canon = serialize_config(c);
  CHECK(canon.size() > 3 * kChunkSize);
  bool changed;
  CHECK(st.save(canon, changed)); CHECK(changed);
  ConfigStore st2(&io);                   // "reboot"
  CHECK(st2.load(text) == ConfigStore::LoadStatus::kLoaded);
  CHECK_EQ(text, canon);
  Config back = parse_ok(text);
  CHECK_EQ(back.pids.size(), (size_t)150);
}

TEST(store_skips_identical_writes) {
  MemBlobIO io;
  ConfigStore st(&io);
  std::string text, canon = serialize_config(parse_ok(kGoodConfig));
  st.load(text);
  bool changed;
  CHECK(st.save(canon, changed)); CHECK(changed);
  int w = io.writes;
  CHECK(st.save(canon, changed)); CHECK(!changed);
  CHECK_EQ(io.writes, w);                 // flash untouched
  ConfigStore st2(&io);
  st2.load(text);
  CHECK(st2.save(canon, changed)); CHECK(!changed);   // also after reboot
  CHECK_EQ(io.writes, w);
}

TEST(store_alternates_slots_and_keeps_latest) {
  MemBlobIO io;
  ConfigStore st(&io);
  std::string text;
  st.load(text);
  bool changed;
  std::string a = serialize_config(parse_ok(big_config(20, 0)));
  std::string b = serialize_config(parse_ok(big_config(20, 1)));
  CHECK(st.save(a, changed));
  int s1 = st.active_slot();
  CHECK(st.save(b, changed));
  CHECK(st.active_slot() != s1);
  ConfigStore st2(&io);
  CHECK(st2.load(text) == ConfigStore::LoadStatus::kLoaded);
  CHECK_EQ(text, b);
}

TEST(store_survives_power_loss_at_every_write) {
  // Interrupt the second save at every possible write boundary: the previous config must always load.
  std::string a = serialize_config(parse_ok(big_config(60, 0)));
  std::string b = serialize_config(parse_ok(big_config(60, 7)));
  for (int cut = 0; cut < 30; cut++) {
    MemBlobIO io;
    ConfigStore st(&io);
    std::string text;
    st.load(text);
    bool changed;
    CHECK(st.save(a, changed));
    io.fail_after = io.writes + cut;
    bool ok = st.save(b, changed);
    ConfigStore st2(&io);
    io.fail_after = -1;
    auto status = st2.load(text);
    CHECK(status != ConfigStore::LoadStatus::kEmpty);
    if (ok) CHECK_EQ(text, b); else CHECK_EQ(text, a);
    // and a retry after reboot succeeds
    CHECK(st2.save(b, changed));
    ConfigStore st3(&io);
    st3.load(text);
    CHECK_EQ(text, b);
  }
}

TEST(store_detects_corruption_and_falls_back) {
  MemBlobIO io;
  ConfigStore st(&io);
  std::string text;
  st.load(text);
  bool changed;
  std::string a = serialize_config(parse_ok(big_config(30, 0)));
  std::string b = serialize_config(parse_ok(big_config(30, 3)));
  st.save(a, changed);
  st.save(b, changed);
  int active = st.active_slot();
  io.m[active * kSlotStride + 1][5] ^= 0xFF;            // bit rot in the newest data chunk
  ConfigStore st2(&io);
  auto status = st2.load(text);
  CHECK(status == ConfigStore::LoadStatus::kLoadedFallback);
  CHECK_EQ(text, a);                                     // previous good config
  CHECK(st2.damaged());
  // both corrupt -> empty (device falls back to "no config"), never crashes
  io.m[(1 - active) * kSlotStride + 1][5] ^= 0xFF;
  ConfigStore st3(&io);
  CHECK(st3.load(text) == ConfigStore::LoadStatus::kEmpty);
  CHECK(text.empty());
}

TEST(store_rejects_unknown_format_and_garbage_header) {
  MemBlobIO io;
  ConfigStore st(&io);
  std::string text, canon = serialize_config(parse_ok(kGoodConfig));
  st.load(text);
  bool changed;
  st.save(canon, changed);
  int slot = st.active_slot();
  io.m[slot * kSlotStride][4] = 99;                      // unknown on-flash format version
  ConfigStore st2(&io);
  CHECK(st2.load(text) == ConfigStore::LoadStatus::kEmpty);
  io.m[slot * kSlotStride].assign(kChunkSize, 0xA5);     // garbage
  ConfigStore st3(&io);
  CHECK(st3.load(text) == ConfigStore::LoadStatus::kEmpty);
  CHECK(!st3.save(std::string(kMaxDataChunks * kChunkSize + 1, 'x'), changed));
}

TEST(store_selection_roundtrip_and_hash_binding) {
  MemBlobIO io;
  ConfigStore st(&io);
  std::vector<bool> sel{true, false, true, true, false, false, false, false, true};
  bool changed;
  CHECK(st.save_selection(0xDEADBEEF, sel, changed)); CHECK(changed);
  int w = io.writes;
  CHECK(st.save_selection(0xDEADBEEF, sel, changed)); CHECK(!changed);   // no rewrite
  CHECK_EQ(io.writes, w);
  std::vector<bool> got;
  CHECK(st.load_selection(0xDEADBEEF, got));
  CHECK(got == sel);
  CHECK(!st.load_selection(0x12345678, got));                           // different config -> ignored
  io.m[kSelectionIndex][17] ^= 1;                                       // corrupt
  CHECK(!st.load_selection(0xDEADBEEF, got));
}

TEST(config_unsupported_future_version_not_persisted_path) {
  // The firmware must refuse a newer schema (E_VERSION) so the stored config is never overwritten.
  Config c;
  ParseResult r = parse_config(with("\"schema_version\":1", "\"schema_version\":7"), c);
  CHECK(!r.ok);
  CHECK(r.errors[0].code == err::kVersion);
}

int main() { return run_all(); }
