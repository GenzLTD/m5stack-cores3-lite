#include "link/ResultView.h"

#include <algorithm>

namespace passport {

namespace {

size_t utf8CharCount(const std::string& text) {
  size_t count = 0;
  for (unsigned char c : text) {
    if ((c & 0xC0) != 0x80) count++;
  }
  return count;
}

std::string truncateUtf8(const std::string& text, size_t maxChars) {
  size_t count = 0;
  for (size_t i = 0; i < text.size(); i++) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if ((c & 0xC0) != 0x80) {
      if (count == maxChars) return text.substr(0, i);
      count++;
    }
  }
  return text;
}

}  // namespace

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

bool parseBoothsView(const std::string& body, GatewayView& out,
                     size_t* inputCount, size_t* selectedCount) {
  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) return false;
  const JsonArray booths = doc["booths"].as<JsonArray>();
  if (booths.isNull()) return false;

  GatewayView view;
  view.kind = "jobfair.nearby";
  view.status = truncateUtf8(doc["event_status"] | "ok", 16);
  if (view.status.empty()) view.status = "ok";
  const std::string eventName = doc["event_name"] | "";
  view.headline = truncateUtf8(eventName.empty() ? "展位指引" : eventName, 24);
  view.ttlSeconds = 120;

  size_t seen = 0;
  size_t selected = 0;
  for (JsonVariant v : booths) {
    seen++;
    if (selected >= 3) continue;
    const char* boothNo = v["booth_no"] | "";
    const char* shortName = v["short_name"] | "";
    if (boothNo == nullptr || shortName == nullptr) continue;
    const std::string booth = boothNo;
    const std::string shortText = shortName;
    if (booth.empty() || shortText.empty()) continue;
    const std::string line = booth + " " + shortText;
    if (utf8CharCount(line) > 20) continue;
    view.lines.push_back(line);
    selected++;
  }
  if (inputCount != nullptr) *inputCount = seen;
  if (selectedCount != nullptr) *selectedCount = selected;
  if (view.lines.empty()) return false;
  out = view;
  return true;
}

}
