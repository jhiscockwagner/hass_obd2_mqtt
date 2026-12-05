#include "obd2_web.h"

#include "esphome/core/log.h"
#include "obd2.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace esphome::obd2 {

static const char *const TAG = "obd2.web";
static constexpr uint32_t kJobTimeoutMs = 20000;

static bool starts_with(const char *s, const char *prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }

bool OBD2WebHandler::canHandle(AsyncWebServerRequest *request) const {
  char buf[AsyncWebServerRequest::URL_BUF_SIZE];
  auto url = request->url_to(buf);
  const char *u = url.c_str();
  auto m = request->method();
  if (m != HTTP_GET && m != HTTP_POST) return false;
  if (starts_with(u, "/api/v1")) return true;
  return m == HTTP_GET && (strcmp(u, "/") == 0 || strcmp(u, "/ui") == 0);
}

void OBD2WebHandler::send_json_(AsyncWebServerRequest *request, int status, const std::string &body) {
  auto *resp = request->beginResponse(status, "application/json", body);
  resp->addHeader("Cache-Control", "no-store");
  request->send(resp);
}

bool OBD2WebHandler::authorized_(AsyncWebServerRequest *request) {
  const std::string &want = this->parent_->auth_header();
  if (want.empty()) return true;
  auto got = request->get_header("Authorization");
  if (got.has_value() && *got == want) return true;
  auto *resp = request->beginResponse(401, "application/json",
                                      std::string("{\"ok\":false,\"error\":{\"code\":\"E_AUTH\",\"message\":\"authentication required\"}}"));
  resp->addHeader("WWW-Authenticate", "Basic realm=\"obd2\"");
  request->send(resp);
  return false;
}

void OBD2WebHandler::handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
  if (index == 0) {
    this->body_.clear();
    this->body_owner_ = request;
    this->body_overflow_ = total > obd2core::kMaxConfigBytes + 1024;
    if (!this->body_overflow_) this->body_.reserve(total);
  }
  if (this->body_owner_ != request || this->body_overflow_) return;
  this->body_.append(reinterpret_cast<const char *>(data), len);
}

void OBD2WebHandler::handleRequest(AsyncWebServerRequest *request) {
  if (!this->authorized_(request)) return;
  char buf[AsyncWebServerRequest::URL_BUF_SIZE];
  auto url = request->url_to(buf);
  std::string path = url.c_str();

  if (path == "/" || path == "/ui") {
    auto *resp = request->beginResponse(200, "text/html", this->parent_->ui_data(), this->parent_->ui_len());
    resp->addHeader("Content-Encoding", "gzip");
    resp->addHeader("Cache-Control", "no-cache");
    request->send(resp);
    return;
  }

  auto job = std::make_shared<Job>();
  job->method = request->method() == HTTP_POST ? "POST" : "GET";
  job->path = path;
  std::string q;
  for (const char *flag : {"dry_run", "apply_defaults"}) {
    if (request->hasParam(flag)) {
      std::string v = request->arg(flag);
      q += (q.empty() ? "" : "&") + std::string(flag) + "=" + (v.empty() ? "1" : v);
    }
  }
  job->query = q;
  if (this->body_owner_ == request) {
    if (this->body_overflow_) {
      this->body_.clear();
      this->body_owner_ = nullptr;
      this->send_json_(request, 413, "{\"ok\":false,\"error\":{\"code\":\"E_TOO_LARGE\",\"message\":\"request body too large\"}}");
      return;
    }
    job->body = std::move(this->body_);
    this->body_.clear();
    this->body_owner_ = nullptr;
  }
  if (!this->parent_->enqueue_job(job)) {
    this->send_json_(request, 409, "{\"ok\":false,\"error\":{\"code\":\"E_BUSY\",\"message\":\"device busy, retry\"}}");
    return;
  }
  uint32_t waited = 0;
  while (!job->done.load() && waited < kJobTimeoutMs) {
    vTaskDelay(pdMS_TO_TICKS(5));
    waited += 5;
  }
  if (!job->done.load()) {
    job->cancelled.store(true);
    this->send_json_(request, 409, "{\"ok\":false,\"error\":{\"code\":\"E_BUSY\",\"message\":\"timed out waiting for the device\"}}");
    return;
  }
  this->send_json_(request, job->result.status, job->result.body);
}

}  // namespace esphome::obd2
