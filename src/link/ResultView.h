#pragma once

#include <ArduinoJson.h>

#include <cstdint>
#include <string>
#include <vector>

namespace passport {

// The gateway's view of one 106 result_show payload.
//
// This lives under src/link/ rather than in main.cpp so that the host test
// job can compile it. main.cpp depends on M5Unified, WiFi and NimBLE, none
// of which exist on the build machine, so a parsing defect there is invisible
// to CI. Moving the code here keeps it reachable from a host test.
struct GatewayView {
  std::string kind = "jobfair.checkin";
  std::string status = "degraded";
  std::string headline;
  std::vector<std::string> lines;
  uint32_t ttlSeconds = 60;
};

// Parses a 106 result_show body. Returns false when the payload is not
// valid JSON, or when kind, status or headline is missing.
bool parseResultView(const std::string& body, GatewayView& out);

}
