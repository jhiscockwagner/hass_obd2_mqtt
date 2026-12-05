// Tests of the REST contract and persistence semantics implemented by DeviceModel.
#include <map>

#include "../../firmware/components/obd2/core_device_model.h"
#include "test_framework.h"

using namespace obd2core;

struct Clock : EngineHooks {
  uint32_t now = 5000;
  std::vector<std::pair<uint32_t, std::vector<uint8_t>>> sent;
  bool can_send(uint32_t id, bool, const uint8_t *d, uint8_t len) override { sent.push_back({id, std::vector<uint8_t>(d, d + len)}); return true; }
  uint32_t millis() override { return now; }
};

struct Mem : BlobIO {
  std::map<uint32_t, std::vector<uint8_t>> m;
  int writes = 0;
  int fail_after = -1;      // power loss: every write from this ordinal on fails
  int fail_once_at = -1;    // transient fault: only the write with this ordinal fails
  int attempts = 0;
  bool read(uint32_t i, uint8_t *b) override {
    auto it = m.find(i);
    if (it == m.end()) return false;
    memcpy(b, it->second.data(), kChunkSize);
    return true;
  }
  bool write(uint32_t i, const uint8_t *b) override {
    int ord = attempts++;
    if (fail_after >= 0 && writes >= fail_after) return false;
    if (fail_once_at >= 0 && ord == fail_once_at) return false;
    m[i].assign(b, b + kChunkSize);
    writes++;
    return true;
  }
};

static std::string cfg_json(const char *extra_pid = "", bool rpm_enabled = true, int mul = 1) {
  std::string s = std::string("{\"schema_version\":1,\"vehicle\":{\"vin\":\"1HGCM82633A004352\",\"make\":\"Honda\",\"model\":\"Accord\",\"year\":2003,\"source\":\"test\",\"match\":\"manual\"},\"pids\":[") +
    "{\"id\":\"RPM\",\"name\":\"Engine speed\",\"group\":\"Engine\",\"tx\":\"7E0\",\"rx\":\"7E8\",\"service\":\"01\",\"pid\":\"0C\",\"bit_start\":0,\"bit_len\":16,\"mul\":" + std::to_string(mul) + ",\"div\":4,\"unit\":\"rpm\",\"state_class\":\"measurement\",\"interval_s\":1,\"enabled\":" + (rpm_enabled ? "true" : "false") + "}," +
    "{\"id\":\"ECT\",\"name\":\"Coolant temperature\",\"group\":\"Engine\",\"tx\":\"7E0\",\"rx\":\"7E8\",\"service\":\"01\",\"pid\":\"05\",\"bit_start\":0,\"bit_len\":8,\"add\":-40,\"unit\":\"°C\",\"device_class\":\"temperature\",\"interval_s\":5,\"enabled\":false}" + extra_pid + "]}";
  return s;
}

static bool contains(const std::string &s, const char *needle) { return s.find(needle) != std::string::npos; }

struct Dev {
  Clock clk;
  Mem io;
  std::unique_ptr<DeviceModel> m;
  Dev() { boot(); }
  void boot() {
    m.reset(new DeviceModel(&clk, &io, {"obd2-test", "1.0.0", "unit"}));
    m->runtime_cb = [this](RuntimeInfo &r) { r.uptime_ms = clk.now; r.can_state = "running"; r.can_bitrate = 500000; r.free_heap = 123456; };
    m->load();
  }
  ApiResult get(const std::string &p, const std::string &q = "") { return m->route("GET", p, q, ""); }
  ApiResult post(const std::string &p, const std::string &body, const std::string &q = "") { return m->route("POST", p, q, body); }
};

static void valid_json(const std::string &s) {
  JsonPull r(s.data(), s.size());
  CHECK(r.skip_value());
  CHECK(r.finish());
}

TEST(api_info_and_empty_state) {
  Dev d;
  ApiResult r = d.get("/api/v1/info");
  CHECK_EQ(r.status, 200);
  valid_json(r.body);
  CHECK(contains(r.body, "\"device_id\":\"obd2-test\""));
  CHECK(contains(r.body, "\"api_version\":1"));
  CHECK(contains(r.body, "\"schema_version\":1"));
  CHECK(d.m->load_status() == "empty");
  for (const char *p : {"/api/v1/status", "/api/v1/vehicle", "/api/v1/config", "/api/v1/pids", "/api/v1/diagnostics", "/api/v1/mqtt"}) {
    ApiResult x = d.get(p);
    CHECK_EQ(x.status, 200);
    valid_json(x.body);
  }
  CHECK_EQ(d.get("/api/v1/nope").status, 404);
  CHECK_EQ(d.m->route("DELETE", "/api/v1/config", "", "").status, 405);
  CHECK_EQ(d.get("/other").status, 404);
}

TEST(api_post_config_persists_and_survives_reboot) {
  Dev d;
  ApiResult r = d.post("/api/v1/config", cfg_json());
  CHECK_EQ(r.status, 200);
  valid_json(r.body);
  CHECK(contains(r.body, "\"persisted\":true"));
  CHECK(contains(r.body, "\"pid_count\":2"));
  CHECK(contains(r.body, "\"enabled_count\":1"));
  CHECK(contains(r.body, ("\"body_crc32\":\"" + hash_hex(crc32(cfg_json())) + "\"").c_str()));
  d.boot();                                    // power cycle
  CHECK(d.m->load_status() == "loaded");
  CHECK_EQ(d.m->config().pids.size(), (size_t)2);
  CHECK(d.m->config().pids[0].enabled);
  CHECK(!d.m->config().pids[1].enabled);
  CHECK_EQ(d.m->config().vehicle.make, std::string("Honda"));
  ApiResult p = d.get("/api/v1/pids");
  CHECK(contains(p.body, "\"selection_persisted\":true"));
}

TEST(api_invalid_config_is_rejected_and_old_kept) {
  Dev d;
  CHECK_EQ(d.post("/api/v1/config", cfg_json()).status, 200);
  std::string hash = d.m->config_hash();
  int writes = d.io.writes;
  // forbidden service
  std::string bad = cfg_json(",{\"id\":\"CLR\",\"name\":\"Clear DTCs\",\"tx\":\"7E0\",\"rx\":\"7E8\",\"service\":\"04\",\"pid\":\"00\",\"bit_len\":8,\"interval_s\":1}");
  ApiResult r = d.post("/api/v1/config", bad);
  CHECK_EQ(r.status, 422);
  CHECK(contains(r.body, "E_FORBIDDEN_SERVICE"));
  CHECK(contains(r.body, "pids[2].service"));
  // malformed json
  r = d.post("/api/v1/config", "{\"schema_version\":1,\"pids\":[{");
  CHECK_EQ(r.status, 400);
  CHECK(contains(r.body, "E_SCHEMA"));
  // wrong version
  std::string v2 = cfg_json();
  v2.replace(v2.find("\"schema_version\":1"), 18, "\"schema_version\":2");
  r = d.post("/api/v1/config", v2);
  CHECK_EQ(r.status, 422);
  CHECK(contains(r.body, "E_VERSION"));
  // too big
  r = d.post("/api/v1/config", std::string(kMaxConfigBytes + 10, ' '));
  CHECK_EQ(r.status, 413);
  CHECK(contains(r.body, "E_TOO_LARGE"));
  // nothing changed: RAM, hash, flash
  CHECK_EQ(d.m->config_hash(), hash);
  CHECK_EQ(d.m->config().pids.size(), (size_t)2);
  CHECK_EQ(d.io.writes, writes);
  d.boot();
  CHECK_EQ(d.m->config_hash(), hash);
}

TEST(api_transient_storage_error_keeps_previous_configuration) {
  // A single failing flash write at every position while replacing the definitions.
  int committed = 0, rejected = 0;
  for (int cut = 0; cut < 8; cut++) {
    Dev d;
    CHECK_EQ(d.post("/api/v1/config", cfg_json("", true, 1)).status, 200);
    std::string h1 = d.m->config_hash();
    d.io.fail_once_at = d.io.attempts + cut;
    ApiResult r = d.post("/api/v1/config", cfg_json("", true, 2));   // changes definitions (mul)
    d.io.fail_once_at = -1;
    if (r.status == 200) {
      committed++;
      CHECK(d.m->config_hash() != h1);
      d.boot();
      CHECK(d.m->config_hash() != h1);
    } else {
      rejected++;
      CHECK_EQ(r.status, 500);
      CHECK(contains(r.body, "E_STORAGE"));
      CHECK_EQ(d.m->config_hash(), h1);                              // RAM unchanged
      d.boot();                                                       // flash agrees with RAM after reboot
      CHECK_EQ(d.m->config_hash(), h1);
      CHECK_EQ(d.m->config().pids.size(), (size_t)2);
      CHECK(d.m->config().pids[0].enabled);
      CHECK_EQ(d.post("/api/v1/config", cfg_json("", true, 2)).status, 200);   // retry works
    }
  }
  CHECK(committed >= 1);
  CHECK(rejected >= 1);
}

TEST(api_power_loss_during_config_update_leaves_a_valid_config) {
  // Power is cut at every possible flash write: after reboot either the old or the new
  // configuration is active in full, never a mixture or an empty device.
  for (int cut = 0; cut < 8; cut++) {
    Dev d;
    CHECK_EQ(d.post("/api/v1/config", cfg_json("", true, 1)).status, 200);
    std::string h1 = d.m->config_hash();
    d.io.fail_after = d.io.writes + cut;
    d.post("/api/v1/config", cfg_json("", true, 2));
    d.io.fail_after = -1;
    d.boot();
    CHECK_EQ(d.m->config().pids.size(), (size_t)2);
    CHECK(d.m->load_status() != std::string("empty"));
    std::string h2 = d.m->config_hash();
    Dev ref;
    ref.post("/api/v1/config", cfg_json("", true, 2));
    CHECK(h2 == h1 || h2 == ref.m->config_hash());
  }
}

TEST(api_dry_run_changes_nothing) {
  Dev d;
  int w = d.io.writes;
  ApiResult r = d.post("/api/v1/config", cfg_json(), "dry_run=1");
  CHECK_EQ(r.status, 200);
  CHECK(contains(r.body, "\"dry_run\":true"));
  CHECK(contains(r.body, "\"persisted\":false"));
  CHECK_EQ(d.io.writes, w);
  CHECK(d.m->config().pids.empty());
  CHECK_EQ(d.post("/api/v1/config", "garbage", "dry_run=1").status, 400);
}

TEST(api_selection_is_device_authoritative) {
  Dev d;
  d.post("/api/v1/config", cfg_json());
  // user (web UI) disables RPM and enables ECT
  ApiResult r = d.post("/api/v1/pids", "{\"set\":{\"RPM\":false,\"ECT\":true}}");
  CHECK_EQ(r.status, 200);
  CHECK(!d.m->config().pids[0].enabled);
  CHECK(d.m->config().pids[1].enabled);
  // HA re-pushes the same definitions with its defaults (RPM on, ECT off): device selection wins
  r = d.post("/api/v1/config", cfg_json());
  CHECK_EQ(r.status, 200);
  CHECK(contains(r.body, "\"preserved_selection\":2"));
  CHECK(!d.m->config().pids[0].enabled);
  CHECK(d.m->config().pids[1].enabled);
  d.boot();
  CHECK(!d.m->config().pids[0].enabled);
  CHECK(d.m->config().pids[1].enabled);
  // explicit reset to the sender's defaults
  r = d.post("/api/v1/config", cfg_json(), "apply_defaults=1");
  CHECK_EQ(r.status, 200);
  CHECK(d.m->config().pids[0].enabled);
  CHECK(!d.m->config().pids[1].enabled);
  d.boot();
  CHECK(d.m->config().pids[0].enabled);
}

TEST(api_new_definitions_preserve_selection_by_id) {
  Dev d;
  d.post("/api/v1/config", cfg_json());
  d.post("/api/v1/pids/ECT", "{\"enabled\":true}");
  std::string extra = ",{\"id\":\"LOAD\",\"name\":\"Engine load\",\"tx\":\"7E0\",\"rx\":\"7E8\",\"service\":\"01\",\"pid\":\"04\",\"bit_len\":8,\"mul\":100,\"div\":255,\"interval_s\":2,\"enabled\":true}";
  ApiResult r = d.post("/api/v1/config", cfg_json(extra.c_str()));
  CHECK_EQ(r.status, 200);
  CHECK_EQ(d.m->config().pids.size(), (size_t)3);
  CHECK(d.m->config().pids[1].enabled);       // preserved (user enabled)
  CHECK(d.m->config().pids[2].enabled);       // new PID takes sender default
  d.boot();
  CHECK(d.m->config().pids[1].enabled);
  CHECK(d.m->config().pids[2].enabled);
}

TEST(api_pids_validation) {
  Dev d;
  d.post("/api/v1/config", cfg_json());
  CHECK_EQ(d.post("/api/v1/pids", "{\"enabled\":[\"RPM\",\"NOPE\"]}").status, 404);
  CHECK(d.m->config().pids[0].enabled);                      // unchanged: all-or-nothing
  CHECK_EQ(d.post("/api/v1/pids", "{}").status, 400);
  CHECK_EQ(d.post("/api/v1/pids", "{\"enabled\":[],\"set\":{}}").status, 400);
  CHECK_EQ(d.post("/api/v1/pids", "nonsense").status, 400);
  CHECK_EQ(d.post("/api/v1/pids/NOPE", "{\"enabled\":true}").status, 404);
  CHECK_EQ(d.post("/api/v1/pids/RPM", "{\"enabled\":\"yes\"}").status, 400);
  CHECK_EQ(d.post("/api/v1/pids", "{\"enabled\":[\"ECT\"]}").status, 200);
  CHECK(!d.m->config().pids[0].enabled);
  CHECK(d.m->config().pids[1].enabled);
  CHECK_EQ(d.m->enabled_count(), (size_t)1);
}

TEST(api_selection_storage_failure_keeps_old_selection) {
  Dev d;
  d.post("/api/v1/config", cfg_json());
  d.io.fail_after = d.io.writes;
  ApiResult r = d.post("/api/v1/pids/ECT", "{\"enabled\":true}");
  d.io.fail_after = -1;
  CHECK_EQ(r.status, 500);
  CHECK(!d.m->config().pids[1].enabled);
}

TEST(api_toggle_does_not_rewrite_definitions) {
  Dev d;
  d.post("/api/v1/config", cfg_json());
  int slot = d.m->route("GET", "/api/v1/diagnostics", "", "").body.find("\"active_slot\":") != std::string::npos ? 1 : 0;
  (void)slot;
  int w = d.io.writes;
  d.post("/api/v1/pids/ECT", "{\"enabled\":true}");
  CHECK_EQ(d.io.writes, w + 1);                // exactly one tiny chunk (selection record)
  d.post("/api/v1/pids/ECT", "{\"enabled\":true}");
  CHECK_EQ(d.io.writes, w + 1);                // idempotent: no flash write at all
}

TEST(api_pids_listing_reports_runtime_state) {
  Dev d;
  d.post("/api/v1/config", cfg_json());
  ApiResult r = d.get("/api/v1/pids");
  valid_json(r.body);
  CHECK(contains(r.body, "\"id\":\"RPM\""));
  CHECK(contains(r.body, "\"has_value\":false"));
  ApiResult s = d.get("/api/v1/status");
  valid_json(s.body);
  CHECK(contains(s.body, "\"enabled\":1"));
  CHECK(contains(s.body, "\"bitrate\":500000"));
}

TEST(api_mqtt_settings_validate_persist_and_hide_password) {
  Dev d;
  ApiResult r = d.post("/api/v1/mqtt", "{\"enabled\":true,\"host\":\"broker.local\",\"port\":1884,\"username\":\"u\",\"password\":\"s3cret\",\"topic_prefix\":\"cars\",\"publish_interval_s\":5}");
  CHECK_EQ(r.status, 200);
  CHECK(d.m->mqtt().enabled);
  CHECK_EQ(d.m->mqtt_generation(), 1u);
  ApiResult g = d.get("/api/v1/mqtt");
  valid_json(g.body);
  CHECK(contains(g.body, "\"password_set\":true"));
  CHECK(!contains(g.body, "s3cret"));
  CHECK(contains(g.body, "cars/obd2-test/telemetry"));
  d.boot();
  CHECK(d.m->mqtt().enabled);
  CHECK_EQ(d.m->mqtt().host, std::string("broker.local"));
  CHECK_EQ(d.m->mqtt().password, std::string("s3cret"));
  CHECK_EQ(d.m->mqtt().port, 1884);
  // validation failures change nothing
  CHECK_EQ(d.post("/api/v1/mqtt", "{\"port\":0}").status, 400);
  CHECK_EQ(d.post("/api/v1/mqtt", "{\"topic_prefix\":\"a/#\"}").status, 400);
  CHECK_EQ(d.post("/api/v1/mqtt", "{\"host\":\"bad host!\"}").status, 400);
  CHECK_EQ(d.post("/api/v1/mqtt", "{\"publish_interval_s\":0}").status, 400);
  CHECK_EQ(d.post("/api/v1/mqtt", "{\"enabled\":true,\"host\":\"\"}").status, 400);
  CHECK_EQ(d.m->mqtt().port, 1884);
  // partial update keeps the stored password
  CHECK_EQ(d.post("/api/v1/mqtt", "{\"publish_interval_s\":30}").status, 200);
  CHECK_EQ(d.m->mqtt().password, std::string("s3cret"));
  CHECK_EQ(d.m->mqtt().publish_interval_s, 30u);
}

TEST(model_rejects_stored_config_with_newer_schema) {
  // Simulate flash written by a future firmware: the device must not run or destroy it silently.
  Dev d;
  d.post("/api/v1/config", cfg_json());
  std::string text = serialize_config(d.m->config(), true);
  text.replace(text.find("\"schema_version\":1"), 18, "\"schema_version\":9");
  ConfigStore st(&d.io);
  std::string cur;
  st.load(cur);
  bool changed;
  st.save(text, changed);
  d.boot();
  CHECK(d.m->load_status() == "stored_config_rejected");
  CHECK(d.m->config().pids.empty());
  CHECK(d.get("/api/v1/diagnostics").body.find("E_VERSION") != std::string::npos);
}

TEST(model_boot_with_corrupt_flash_is_safe) {
  Dev d;
  d.post("/api/v1/config", cfg_json());
  for (auto &kv : d.io.m) kv.second.assign(kChunkSize, 0x5A);   // trash everything
  d.boot();
  CHECK(d.m->config().pids.empty());
  CHECK_EQ(d.get("/api/v1/status").status, 200);
  CHECK_EQ(d.post("/api/v1/config", cfg_json()).status, 200);    // and it can be provisioned again
}

TEST(model_runs_polling_after_config_push) {
  Dev d;
  d.post("/api/v1/config", cfg_json());
  // responder
  for (int i = 0; i < 4000; i++) {
    d.clk.now += 5;
    d.m->engine().loop();
    if (!d.clk.sent.empty()) {
      auto s = d.clk.sent.back();
      d.clk.sent.clear();
      if (s.second[1] == 0x01 && s.second[2] == 0x0C) {
        uint8_t f[8] = {4, 0x41, 0x0C, 0x1A, 0xF8, 0, 0, 0};
        d.m->engine().on_can_frame(0x7E8, false, f, 8);
      } else if (s.second[1] == 0x01 && s.second[2] == 0x00) {
        uint8_t f[8] = {6, 0x41, 0x00, 0xBE, 0x1F, 0xA8, 0x13, 0};
        d.m->engine().on_can_frame(0x7E8, false, f, 8);
      }
    }
  }
  ApiResult r = d.get("/api/v1/pids");
  CHECK(contains(r.body, "\"value\":1726"));
  ApiResult v = d.get("/api/v1/vehicle");
  valid_json(v.body);
  CHECK(contains(v.body, "\"obd_connected\":true"));
  std::string tele = d.m->telemetry_payload(1700000000);
  CHECK(contains(tele.c_str(), "\"RPM\""));
  CHECK(!contains(tele.c_str(), "\"ECT\""));   // disabled
}

int main() { return run_all(); }
