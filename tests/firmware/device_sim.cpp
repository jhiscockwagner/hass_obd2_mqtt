// Host simulator of the firmware's DeviceModel for contract tests.
//
// Protocol on stdin/stdout (binary safe, one request at a time):
//   request : "<METHOD> <PATH> <QUERY|-> <BODYLEN>\n" + BODY
//             "REBOOT\n"                       reload the model from the persisted "flash" directory
//             "FAIL_WRITES <n>\n"              make every flash write from the n-th next one fail (-1 = off)
//             "POLL <ms>\n"                    advance simulated time and run the engine with a built-in ECU
//   response: "<STATUS> <LEN>\n" + BODY
// Flash is a directory of 1920-byte chunk files, so state survives REBOOT exactly like NVS would.
#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>

#include "../../firmware/components/obd2/core_device_model.h"

using namespace obd2core;

struct FileFlash : BlobIO {
  std::string dir;
  int writes_until_fail = -1;
  explicit FileFlash(std::string d) : dir(std::move(d)) { mkdir(dir.c_str(), 0755); }
  std::string path(uint32_t i) const { return dir + "/chunk_" + std::to_string(i); }
  bool read(uint32_t i, uint8_t *b) override {
    std::ifstream f(path(i), std::ios::binary);
    if (!f) return false;
    f.read(reinterpret_cast<char *>(b), kChunkSize);
    return static_cast<size_t>(f.gcount()) == kChunkSize;
  }
  bool write(uint32_t i, const uint8_t *b) override {
    if (writes_until_fail == 0) return false;
    if (writes_until_fail > 0) writes_until_fail--;
    std::ofstream f(path(i), std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char *>(b), kChunkSize);
    return static_cast<bool>(f);
  }
};

struct SimClock : EngineHooks {
  uint32_t now = 10000;
  DeviceModel *model = nullptr;
  std::map<std::string, std::vector<uint8_t>> table;
  struct In { uint32_t id; uint8_t d[8]; };
  std::vector<In> inbox;
  bool can_send(uint32_t id, bool, const uint8_t *d, uint8_t) override {
    if (id != 0x7DF && id != 0x7E0) return true;
    size_t n = d[0];
    if (n < 1 || n > 7) return true;
    std::vector<uint8_t> req(d + 1, d + 1 + n);
    auto it = table.find(to_hex(req));
    std::vector<uint8_t> payload = it == table.end() ? std::vector<uint8_t>{0x7F, req[0], 0x31} : it->second;
    if (payload.size() <= 7) {
      In f{};
      f.id = 0x7E8;
      f.d[0] = static_cast<uint8_t>(payload.size());
      memcpy(f.d + 1, payload.data(), payload.size());
      inbox.push_back(f);
    }
    return true;
  }
  uint32_t millis() override { return now; }
};

static std::unique_ptr<DeviceModel> boot(SimClock &clk, FileFlash &flash) {
  std::unique_ptr<DeviceModel> m(new DeviceModel(&clk, &flash, {"obd2-sim", "1.0.0-sim", "host-sim"}));
  m->runtime_cb = [&clk](RuntimeInfo &r) { r.uptime_ms = clk.now; r.can_state = "active"; r.can_bitrate = 500000; r.free_heap = 100000; };
  m->load();
  clk.model = m.get();
  return m;
}

int main(int argc, char **argv) {
  std::string dir = argc > 1 ? argv[1] : "/tmp/obd2_sim_flash";
  FileFlash flash(dir);
  SimClock clk;
  clk.table["010C"] = {0x41, 0x0C, 0x1A, 0xF8};   // 1726 rpm
  clk.table["0105"] = {0x41, 0x05, 0x7B};         // 83 C
  clk.table["0100"] = {0x41, 0x00, 0xBE, 0x1F, 0xA8, 0x13};
  auto model = boot(clk, flash);
  std::string line;
  while (std::getline(std::cin, line)) {
    if (line == "REBOOT") { model = boot(clk, flash); printf("200 2\nok"); fflush(stdout); continue; }
    if (line.compare(0, 11, "FAIL_WRITES") == 0) { flash.writes_until_fail = atoi(line.c_str() + 12); printf("200 2\nok"); fflush(stdout); continue; }
    if (line.compare(0, 4, "POLL") == 0) {
      int ms = atoi(line.c_str() + 5);
      for (int t = 0; t < ms; t += 5) {
        clk.now += 5;
        model->engine().loop();
        auto frames = clk.inbox;
        clk.inbox.clear();
        for (auto &f : frames) model->engine().on_can_frame(f.id, false, f.d, 8);
      }
      printf("200 2\nok"); fflush(stdout); continue;
    }
    char method[16], path[256], query[256];
    size_t blen = 0;
    if (sscanf(line.c_str(), "%15s %255s %255s %zu", method, path, query, &blen) != 4) { printf("400 0\n"); fflush(stdout); continue; }
    std::string body(blen, '\0');
    std::cin.read(&body[0], static_cast<std::streamsize>(blen));
    ApiResult r = model->route(method, path, std::string(query) == "-" ? "" : query, body);
    printf("%d %zu\n", r.status, r.body.size());
    fwrite(r.body.data(), 1, r.body.size(), stdout);
    fflush(stdout);
  }
  return 0;
}
