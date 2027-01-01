// Host-side unit tests for the gateway's parsing of a 106 result_show body.
//
// The parser used to live in src/main.cpp, where the host test job could
// not reach it: main.cpp needs M5Unified, WiFi and NimBLE, so nothing the
// gateway does with a 106 response was covered by CI. The code now lives in
// src/link/ResultView.cpp and is covered here.
//
// Build and run (see .github/workflows/ci.yml):
//   g++ -std=c++17 -Wall -Wextra -Werror -Wno-unused-parameter
//       -isystem .deps/ArduinoJson/src -Itests/stubs -Isrc
//       tests/test_result_view.cpp src/link/ResultView.cpp
//       -o build/host-tests-result-view
//   ./build/host-tests-result-view

#include <cstdio>
#include <string>

#include "link/ResultView.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const char* expr, int line) {
  g_checks++;
  if (!ok) {
    g_failures++;
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, expr);
  }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

void testParsesCompletePayload() {
  passport::GatewayView view;
  const bool ok = passport::parseResultView(
      "{\"kind\":\"jobfair.checkin\",\"status\":\"ok\","
      "\"headline\":\"A-12 已签到\",\"lines\":[\"排队 3 人\",\"窗口 2\"],"
      "\"ttl_s\":90}",
      view);
  CHECK(ok);
  CHECK(view.kind == "jobfair.checkin");
  CHECK(view.status == "ok");
  CHECK(view.headline == "A-12 已签到");
  CHECK(view.lines.size() == 2);
  if (view.lines.size() == 2) {
    CHECK(view.lines[0] == "排队 3 人");
    CHECK(view.lines[1] == "窗口 2");
  }
  CHECK(view.ttlSeconds == 90);
}

void testRejectsMalformedJson() {
  passport::GatewayView view;
  CHECK(!passport::parseResultView("{not json", view));
  CHECK(!passport::parseResultView("", view));
}

void testRequiresKindStatusAndHeadline() {
  passport::GatewayView view;
  CHECK(!passport::parseResultView(
      "{\"status\":\"ok\",\"headline\":\"x\"}", view));
  CHECK(!passport::parseResultView(
      "{\"kind\":\"device.status\",\"headline\":\"x\"}", view));
  CHECK(!passport::parseResultView(
      "{\"kind\":\"device.status\",\"status\":\"ok\"}", view));
  CHECK(!passport::parseResultView(
      "{\"kind\":\"\",\"status\":\"ok\",\"headline\":\"x\"}", view));
}

void testAcceptsPayloadWithoutLines() {
  passport::GatewayView view;
  const bool ok = passport::parseResultView(
      "{\"kind\":\"device.status\",\"status\":\"ok\",\"headline\":\"ready\"}",
      view);
  CHECK(ok);
  CHECK(view.lines.empty());
}

void testAcceptsEmptyLinesArray() {
  passport::GatewayView view;
  const bool ok = passport::parseResultView(
      "{\"kind\":\"device.status\",\"status\":\"ok\",\"headline\":\"ready\","
      "\"lines\":[]}",
      view);
  CHECK(ok);
  CHECK(view.lines.empty());
}

void testDefaultsTtlToSixtySeconds() {
  passport::GatewayView view;
  const bool ok = passport::parseResultView(
      "{\"kind\":\"device.status\",\"status\":\"ok\",\"headline\":\"ready\"}",
      view);
  CHECK(ok);
  CHECK(view.ttlSeconds == 60);
}

void testCoercesNonStringLineEntriesToEmpty() {
  passport::GatewayView view;
  const bool ok = passport::parseResultView(
      "{\"kind\":\"device.status\",\"status\":\"ok\",\"headline\":\"ready\","
      "\"lines\":[\"kept\",42,null]}",
      view);
  CHECK(ok);
  // A non-string entry has no const char* representation, so it becomes an
  // empty string rather than being dropped. The badge-facing contract caps
  // the line count, not the line content, so the relay stays consistent.
  CHECK(view.lines.size() == 3);
  if (view.lines.size() == 3) {
    CHECK(view.lines[0] == "kept");
    CHECK(view.lines[1].empty());
    CHECK(view.lines[2].empty());
  }
}

void testClearsLinesBetweenCalls() {
  passport::GatewayView view;
  passport::parseResultView(
      "{\"kind\":\"device.status\",\"status\":\"ok\",\"headline\":\"ready\","
      "\"lines\":[\"first\",\"second\"]}",
      view);
  CHECK(view.lines.size() == 2);
  passport::parseResultView(
      "{\"kind\":\"device.status\",\"status\":\"ok\",\"headline\":\"again\"}",
      view);
  CHECK(view.lines.empty());
}

void testBoothsViewSelectsUpToThreeAndSkipsBadRows() {
  const std::string body =
      "{\"event_id\":\"sim\",\"event_name\":\"Expo\",\"event_status\":\"open\","
      "\"count\":6,\"booths\":["
      "{\"booth_no\":\"A01\",\"short_name\":\"\xE5\x8D\x8E\xE4\xB8\xBA\"},"
      "{\"booth_no\":\"A02\",\"short_name\":\"\"},"
      "{\"booth_no\":\"A03\",\"short_name\":\"01234567890123456789\"},"
      "{\"booth_no\":\"A04\",\"short_name\":\"Acme\"},"
      "{\"booth_no\":\"A05\",\"short_name\":\"Beta\"},"
      "{\"booth_no\":\"A06\",\"short_name\":\"Gamma\"}]}";
  passport::GatewayView view;
  size_t in = 0;
  size_t sel = 0;
  const bool ok = passport::parseBoothsView(body, view, &in, &sel);
  CHECK(ok);
  CHECK(in == 6);
  CHECK(sel == 3);
  CHECK(view.kind == "jobfair.nearby");
  CHECK(view.status == "open");
  CHECK(view.headline == "Expo");
  CHECK(view.ttlSeconds == 120);
  CHECK(view.lines.size() == 3);
  if (view.lines.size() == 3) {
    CHECK(view.lines[0] == "A01 \xE5\x8D\x8E\xE4\xB8\xBA");
    CHECK(view.lines[1] == "A04 Acme");
    CHECK(view.lines[2] == "A05 Beta");
  }
}

void testBoothsViewRejectsWhenNothingDisplayable() {
  passport::GatewayView view;
  size_t in = 0;
  size_t sel = 0;
  CHECK(!passport::parseBoothsView(
      "{\"event_name\":\"Expo\",\"event_status\":\"open\",\"booths\":["
      "{\"booth_no\":\"A02\",\"short_name\":\"\"},"
      "{\"booth_no\":\"A03\",\"short_name\":\"01234567890123456789\"}]}",
      view, &in, &sel));
  CHECK(in == 2);
  CHECK(sel == 0);
  CHECK(!passport::parseBoothsView("{not json", view));
  CHECK(!passport::parseBoothsView(
      "{\"event_name\":\"Expo\",\"event_status\":\"open\"}", view));
}

void testBoothsViewClipsHeadlineToTwentyFourChars() {
  passport::GatewayView view;
  const bool ok = passport::parseBoothsView(
      "{\"event_name\":\"ABCDEFGHIJKLMNOPQRSTUVWXYZ1234\","
      "\"event_status\":\"closed\",\"booths\":["
      "{\"booth_no\":\"B01\",\"short_name\":\"Beta\"}]}",
      view);
  CHECK(ok);
  CHECK(view.headline.size() == 24);
  CHECK(view.status == "closed");
  CHECK(view.lines.size() == 1);
  if (view.lines.size() == 1) CHECK(view.lines[0] == "B01 Beta");
}

void testKeepsMultiByteCharactersIntact() {
  passport::GatewayView view;
  const bool ok = passport::parseResultView(
      "{\"kind\":\"jobfair.nearby\",\"status\":\"ok\","
      "\"headline\":\"工位 A-12\",\"lines\":[\"3 人排队\"]}",
      view);
  CHECK(ok);
  CHECK(view.headline == "工位 A-12");
  CHECK(view.lines.size() == 1);
  if (view.lines.size() == 1) {
    CHECK(view.lines[0] == "3 人排队");
  }
}

}  // namespace

int main() {
  testParsesCompletePayload();
  testRejectsMalformedJson();
  testRequiresKindStatusAndHeadline();
  testAcceptsPayloadWithoutLines();
  testAcceptsEmptyLinesArray();
  testDefaultsTtlToSixtySeconds();
  testCoercesNonStringLineEntriesToEmpty();
  testClearsLinesBetweenCalls();
  testBoothsViewSelectsUpToThreeAndSkipsBadRows();
  testBoothsViewRejectsWhenNothingDisplayable();
  testBoothsViewClipsHeadlineToTwentyFourChars();
  testKeepsMultiByteCharactersIntact();

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
