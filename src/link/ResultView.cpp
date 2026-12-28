#include "link/ResultView.h"

namespace passport {

bool parseResultView(const std::string& body, GatewayView& out) {
  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) return false;
  const char* kind = doc["kind"] | "";
  const char* status = doc["status"] | "";
  const char* headline = doc["headline"] | "";
  if (kind[0] == '\0' || status[0] == '\0' || headline[0] == '\0') {
    return false;
  }
  out.kind = kind;
  out.status = status;
  out.headline = headline;
  out.lines.clear();
  // Bind the array to a local before iterating. A nested member access such
  // as doc["d"]["proto"].as<JsonArray>() hands back a reference into the
  // temporary MemberProxy chain, which GCC reports as -Wdangling-reference.
  // A single-level access returns a value copy, so binding here keeps both
  // forms on the same footing and matches LinkSession.cpp.
  const JsonArray lines = doc["lines"].as<JsonArray>();
  for (JsonVariant line : lines) {
    const char* value = line | "";
    out.lines.push_back(value == nullptr ? "" : value);
  }
  out.ttlSeconds = doc["ttl_s"] | 60;
  return true;
}

}
