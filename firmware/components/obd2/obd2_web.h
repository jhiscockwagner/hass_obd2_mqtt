#pragma once

#include "esphome/core/defines.h"
#include "esphome/components/web_server_base/web_server_base.h"

#include <memory>
#include <string>

namespace esphome::obd2 {

class OBD2Component;
struct Job;

// Serves the REST API (/api/v1/*) and the embedded single-page UI.  The handler runs in the HTTP
// server task; every API call is turned into a Job executed by the component's main loop.
class OBD2WebHandler : public AsyncWebHandler {
 public:
  explicit OBD2WebHandler(OBD2Component *parent) : parent_(parent) {}
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
  void handleBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) override;
  bool isRequestHandlerTrivial() const override { return false; }

 protected:
  void send_json_(AsyncWebServerRequest *request, int status, const std::string &body);
  bool authorized_(AsyncWebServerRequest *request);

  OBD2Component *parent_;
  // One body upload at a time (config documents are large; this bounds peak memory).
  std::string body_;
  const AsyncWebServerRequest *body_owner_{nullptr};
  bool body_overflow_{false};
};

}  // namespace esphome::obd2
