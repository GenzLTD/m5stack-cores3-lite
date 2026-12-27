// Host-side unit tests for the device-link v1 framing layer and session
// state machine.
//
// These run on the build machine (g++), not on the device: the protocol
// logic under src/link/ is deliberately free of hardware dependencies so it
// can be verified without flashing a board. The BLE transport
// (src/link/PassportBle.cpp) is the only part that needs real hardware and
// is therefore not covered here — it is guarded by the firmware build.
//
// Build and run (see .github/workflows/ci.yml):
//   g++ -std=c++17 -Wall -Wextra -Werror -Wno-unused-parameter
//       -isystem .deps/ArduinoJson/src -Itests/stubs -Isrc
//       tests/test_link_protocol.cpp
//       src/link/LinkFramer.cpp src/link/LinkSession.cpp
//       -o build/host-tests
//   ./build/host-tests

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <ArduinoJson.h>

#include "link/LinkFramer.h"
#include "link/LinkSession.h"

// Driven by the shim in tests/stubs/Arduino.h.
uint32_t g_test_millis = 0;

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

std::string repeat(const std::string& unit, int times) {
  std::string out;
  for (int i = 0; i < times; i++) {
    out += unit;
  }
  return out;
}

// Frames produced by LinkSession carry the 0x0A terminator; ArduinoJson
// tolerates trailing whitespace, but stripping it keeps the assertions
// independent of that leniency.
std::string stripTerminator(const std::string& frame) {
  std::string out = frame;
  while (!out.empty() && out.back() == '\n') {
    out.pop_back();
  }
  return out;
}

// Returns the last sent frame of the given message type, or an empty string.
std::string lastFrameOfType(const std::vector<std::string>& frames,
                             const char* type) {
  for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
    JsonDocument doc;
    if (deserializeJson(doc, stripTerminator(*it))) {
      continue;
    }
    const char* t = doc["t"] | "";
    if (t != nullptr && std::strcmp(t, type) == 0) {
      return stripTerminator(*it);
    }
  }
  return "";
}

// Returns the "code" of the last sent err frame, or an empty string.
std::string lastErrorCode(const std::vector<std::string>& frames) {
  for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
    JsonDocument doc;
    if (deserializeJson(doc, stripTerminator(*it))) {
      continue;
    }
    const char* t = doc["t"] | "";
    if (t == nullptr || std::strcmp(t, "err") != 0) {
      continue;
    }
    const char* code = doc["d"]["code"] | "";
    return code == nullptr ? "" : code;
  }
  return "";
}

std::string helloJson(int version, const std::vector<int>& protos) {
  JsonDocument doc;
  doc["v"] = version;
  doc["t"] = "hello";
  doc["m"] = "m-hello";
  JsonArray protos_ = doc["d"]["proto"].to<JsonArray>();
  for (int proto : protos) {
    protos_.add(proto);
  }
  std::string out;
  serializeJson(doc, out);
  return out;
}

std::string resultShowJson(const std::string& kind, const std::string& headline,
                           const std::vector<std::string>& lines, int ttl) {
  JsonDocument doc;
  doc["v"] = 1;
  doc["t"] = "result_show";
  doc["m"] = "m-result";
  JsonObject payload = doc["d"].to<JsonObject>();
  payload["kind"] = kind;
  payload["status"] = "ok";
  payload["headline"] = headline;
  JsonArray lines_ = payload["lines"].to<JsonArray>();
  for (const std::string& line : lines) {
    lines_.add(line);
  }
  payload["ttl_s"] = ttl;
  std::string out;
  serializeJson(doc, out);
  return out;
}

// Drives a LinkSession and records everything it emits.
class SessionHarness {
 public:
  SessionHarness()
      : session_("m5sticks3/0.1.0", "P0001", "https://example.invalid/entry",
                 passport::ScreenSpec{320, 240}, 2, true) {
    session_.setSendCallback(
        [this](const std::string& frame) { frames_.push_back(frame); });
    session_.setStateCallback(
        [this](passport::LinkState state) { states_.push_back(state); });
    session_.setResultCallback([this](const passport::ResultShow& result) {
      lastResult_ = result;
      return acceptResult_;
    });
    session_.setDisconnectCallback([this]() { disconnects_++; });
  }

  passport::LinkSession& session() { return session_; }
  const std::vector<std::string>& frames() const { return frames_; }
  int disconnects() const { return disconnects_; }
  const passport::ResultShow& lastResult() const { return lastResult_; }
  bool acceptResult() const { return acceptResult_; }
  void setAcceptResult(bool value) { acceptResult_ = value; }

  std::string lastErrorCode() const { return ::lastErrorCode(frames_); }
  std::string lastFrameOfType(const char* type) const {
    return ::lastFrameOfType(frames_, type);
  }

 private:
  passport::LinkSession session_;
  std::vector<std::string> frames_;
  std::vector<passport::LinkState> states_;
  passport::ResultShow lastResult_;
  bool acceptResult_ = true;
  int disconnects_ = 0;
};

// Connects a session and completes the hello handshake.
void bindSession(SessionHarness& harness) {
  harness.session().setMtu(247);
  harness.session().onConnected(1000);
  harness.session().handleFrame(helloJson(1, {1}), 1100);
}

// --- framing -------------------------------------------------------------

void testFramerSplitsOnTerminator() {
  passport::LinkFramer framer;
  std::vector<std::string> frames;
  std::vector<std::string> errors;
  framer.setFrameCallback(
      [&frames](const std::string& frame) { frames.push_back(frame); });
  framer.setErrorCallback(
      [&errors](const char* code) { errors.push_back(code); });

  const std::string chunk = "{\"t\":\"hello\"}\n{\"t\":\"ping\"}\n";
  framer.push(reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size(), 100);

  CHECK(frames.size() == 2);
  CHECK(frames.size() > 0 && frames[0] == "{\"t\":\"hello\"}");
  CHECK(frames.size() > 1 && frames[1] == "{\"t\":\"ping\"}");
  CHECK(errors.empty());
  CHECK(framer.pendingBytes() == 0);
}

void testFramerIgnoresEmptyLines() {
  passport::LinkFramer framer;
  std::vector<std::string> frames;
  framer.setFrameCallback(
      [&frames](const std::string& frame) { frames.push_back(frame); });

  const std::string chunk = "\n\n";
  framer.push(reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size(), 100);

  CHECK(frames.empty());
  CHECK(framer.pendingBytes() == 0);
}

void testFramerReassemblesSplitFrame() {
  passport::LinkFramer framer;
  std::vector<std::string> frames;
  framer.setFrameCallback(
      [&frames](const std::string& frame) { frames.push_back(frame); });

  const std::string head = "{\"t\":\"hel";
  const std::string tail = "lo\"}\n";
  framer.push(reinterpret_cast<const uint8_t*>(head.data()), head.size(), 100);
  CHECK(frames.empty());
  CHECK(framer.pendingBytes() == head.size());
  framer.push(reinterpret_cast<const uint8_t*>(tail.data()), tail.size(), 110);

  CHECK(frames.size() == 1);
  CHECK(frames.size() > 0 && frames[0] == "{\"t\":\"hello\"}");
  CHECK(framer.pendingBytes() == 0);
}

void testFramerRejectsOversizedFrame() {
  passport::LinkFramer framer;
  std::vector<std::string> errors;
  framer.setErrorCallback(
      [&errors](const char* code) { errors.push_back(code); });

  const std::string oversized(passport::kMaxFrameBytes, 'x');
  framer.push(reinterpret_cast<const uint8_t*>(oversized.data()),
              oversized.size(), 100);

  CHECK(errors.size() == 1);
  CHECK(errors.size() > 0 && errors[0] == "FRAME_TOO_LARGE");
  CHECK(framer.pendingBytes() == 0);
}

void testFramerDropsPartialFrameOnTimeout() {
  passport::LinkFramer framer;
  const std::string partial = "{\"t\":\"hel";
  framer.push(reinterpret_cast<const uint8_t*>(partial.data()), partial.size(),
              100);

  framer.poll(100 + passport::kPartialFrameTimeoutMs - 1);
  CHECK(framer.pendingBytes() == partial.size());

  framer.poll(100 + passport::kPartialFrameTimeoutMs);
  CHECK(framer.pendingBytes() == 0);
}

void testFramerResetClearsBuffer() {
  passport::LinkFramer framer;
  const std::string partial = "{\"t\":\"hel";
  framer.push(reinterpret_cast<const uint8_t*>(partial.data()), partial.size(),
              100);
  CHECK(framer.pendingBytes() == partial.size());

  framer.reset();
  CHECK(framer.pendingBytes() == 0);
}

// --- session -------------------------------------------------------------

void testSessionRejectsMtuBelowMinimum() {
  SessionHarness harness;
  harness.session().setMtu(passport::kMinMtu - 1);
  harness.session().onConnected(1000);

  CHECK(harness.session().state() == passport::LinkState::Connected);
  CHECK(harness.lastErrorCode() == "MTU_TOO_SMALL");
}

void testSessionAcceptsMinimumMtu() {
  SessionHarness harness;
  harness.session().setMtu(passport::kMinMtu);
  harness.session().onConnected(1000);

  CHECK(harness.frames().empty());
}

void testSessionBindsOnHello() {
  SessionHarness harness;
  bindSession(harness);

  CHECK(harness.session().state() == passport::LinkState::Bound);
  const std::string ack = harness.lastFrameOfType("hello_ack");
  CHECK(ack.find("\"proto\":[1]") != std::string::npos);
  CHECK(ack.find("\"short_id\":\"P0001\"") != std::string::npos);
  CHECK(ack.find("\"screen\":{\"w\":320,\"h\":240}") != std::string::npos);
}

void testSessionRejectsUnsupportedProtocolVersion() {
  SessionHarness harness;
  harness.session().setMtu(247);
  harness.session().onConnected(1000);
  harness.session().handleFrame(helloJson(2, {2}), 1100);

  CHECK(harness.lastErrorCode() == "PROTO_UNSUPPORTED");
  CHECK(harness.session().state() == passport::LinkState::Fault);
  CHECK(harness.disconnects() == 1);
}

void testSessionRejectsHelloWithoutCommonProtocol() {
  SessionHarness harness;
  harness.session().setMtu(247);
  harness.session().onConnected(1000);
  harness.session().handleFrame(helloJson(1, {2}), 1100);

  CHECK(harness.lastErrorCode() == "PROTO_UNSUPPORTED");
  CHECK(harness.session().state() == passport::LinkState::Fault);
}

void testSessionRejectsFrameWithoutMessageId() {
  SessionHarness harness;
  harness.session().setMtu(247);
  harness.session().onConnected(1000);
  harness.session().handleFrame("{\"v\":1,\"t\":\"hello\"}", 1100);

  CHECK(harness.lastErrorCode() == "BAD_JSON");
}

void testSessionRejectsMalformedJson() {
  SessionHarness harness;
  harness.session().setMtu(247);
  harness.session().onConnected(1000);
  harness.session().handleFrame("{not json", 1100);

  CHECK(harness.lastErrorCode() == "BAD_JSON");
}

void testSessionTimesOutWaitingForHello() {
  SessionHarness harness;
  harness.session().setMtu(247);
  harness.session().onConnected(1000);
  harness.session().tick(1000 + passport::kHelloTimeoutMs);

  CHECK(harness.session().state() == passport::LinkState::Fault);
  CHECK(harness.disconnects() == 1);
}

void testSessionRequiresHelloBeforeResult() {
  SessionHarness harness;
  harness.session().setMtu(247);
  harness.session().onConnected(1000);
  harness.session().handleFrame(
      resultShowJson("jobfair.checkin", "ok", {"line"}, 60), 1100);

  CHECK(harness.lastErrorCode() == "NOT_READY");
}

void testSessionAcceptsValidResultShow() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().handleFrame(
      resultShowJson("jobfair.checkin", "签到成功", {"第一行", "第二行"}, 60),
      2000);

  CHECK(harness.session().state() == passport::LinkState::Showing);
  CHECK(harness.lastFrameOfType("result_ack").find("\"shown\":true") !=
        std::string::npos);
  CHECK(harness.lastResult().kind == "jobfair.checkin");
  CHECK(harness.lastResult().lines.size() == 2);
}

void testSessionRejectsDisallowedResultKind() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().handleFrame(
      resultShowJson("jobfair.secret", "ok", {"line"}, 60), 2000);

  CHECK(harness.lastErrorCode() == "BAD_JSON");
  CHECK(harness.session().state() == passport::LinkState::Bound);
}

void testSessionEnforcesHeadlineLength() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().handleFrame(
      resultShowJson("device.status", repeat("a", passport::kHeadlineMaxChars),
                     {"line"}, 60),
      2000);
  CHECK(harness.session().state() == passport::LinkState::Showing);

  SessionHarness tooLong;
  bindSession(tooLong);
  tooLong.session().handleFrame(
      resultShowJson("device.status",
                     repeat("a", passport::kHeadlineMaxChars + 1), {"line"}, 60),
      2000);
  CHECK(tooLong.lastErrorCode() == "BAD_JSON");
  CHECK(tooLong.session().state() == passport::LinkState::Bound);
}

// The headline limit counts UTF-8 characters, not bytes: 24 CJK characters
// are 72 bytes but must still pass.
void testSessionCountsUtf8CharactersNotBytes() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().handleFrame(
      resultShowJson("device.status",
                     repeat("签", passport::kHeadlineMaxChars), {"line"}, 60),
      2000);
  CHECK(harness.session().state() == passport::LinkState::Showing);

  SessionHarness tooLong;
  bindSession(tooLong);
  tooLong.session().handleFrame(
      resultShowJson("device.status",
                     repeat("签", passport::kHeadlineMaxChars + 1), {"line"}, 60),
      2000);
  CHECK(tooLong.lastErrorCode() == "BAD_JSON");
}

void testSessionEnforcesLineCountAndLength() {
  SessionHarness tooManyLines;
  bindSession(tooManyLines);
  tooManyLines.session().handleFrame(
      resultShowJson("device.status", "ok",
                     {"1", "2", "3", std::string(passport::kMaxLines + 1, 'x')},
                     60),
      2000);
  CHECK(tooManyLines.lastErrorCode() == "BAD_JSON");

  SessionHarness tooLongLine;
  bindSession(tooLongLine);
  tooLongLine.session().handleFrame(
      resultShowJson("device.status", "ok",
                     {std::string(passport::kLineMaxChars + 1, 'x')}, 60), 2000);
  CHECK(tooLongLine.lastErrorCode() == "BAD_JSON");
}

void testSessionEnforcesTtlRange() {
  SessionHarness tooShort;
  bindSession(tooShort);
  tooShort.session().handleFrame(
      resultShowJson("device.status", "ok", {"line"},
                     passport::kTtlMinSeconds - 1),
      2000);
  CHECK(tooShort.lastErrorCode() == "BAD_JSON");

  SessionHarness tooLong;
  bindSession(tooLong);
  tooLong.session().handleFrame(
      resultShowJson("device.status", "ok", {"line"},
                     passport::kTtlMaxSeconds + 1),
      2000);
  CHECK(tooLong.lastErrorCode() == "BAD_JSON");

  SessionHarness inRange;
  bindSession(inRange);
  inRange.session().handleFrame(
      resultShowJson("device.status", "ok", {"line"},
                     passport::kTtlMaxSeconds),
      2000);
  CHECK(inRange.session().state() == passport::LinkState::Showing);
}

void testSessionRejectsSecondResultWhileShowing() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().handleFrame(
      resultShowJson("device.status", "ok", {"line"}, 60), 2000);
  CHECK(harness.session().state() == passport::LinkState::Showing);

  harness.session().handleFrame(
      resultShowJson("device.status", "ok again", {"line"}, 60), 2100);
  CHECK(harness.lastErrorCode() == "BUSY");
}

void testSessionReturnsToBoundAfterTtlExpires() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().handleFrame(
      resultShowJson("device.status", "ok", {"line"}, 60), 2000);
  CHECK(harness.session().state() == passport::LinkState::Showing);

  harness.session().tick(2000 + 60000);
  CHECK(harness.session().state() == passport::LinkState::Bound);
}

void testSessionAnswersPingWithPong() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().handleFrame("{\"v\":1,\"t\":\"ping\",\"m\":\"m-ping\"}", 2000);

  const std::string pong = harness.lastFrameOfType("pong");
  CHECK(!pong.empty());
  CHECK(pong.find("\"m-ping\"") != std::string::npos);
}

void testSessionRejectsUnknownMessageType() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().handleFrame("{\"v\":1,\"t\":\"bogus\",\"m\":\"m-x\"}", 2000);

  CHECK(harness.lastErrorCode() == "UNKNOWN_TYPE");
}

void testSessionFaultsAfterThreeProtocolErrors() {
  SessionHarness harness;
  bindSession(harness);

  harness.session().handleFrame("{\"v\":1,\"t\":\"bogus\",\"m\":\"m-1\"}", 2000);
  harness.session().handleFrame("{\"v\":1,\"t\":\"bogus\",\"m\":\"m-2\"}", 2100);
  CHECK(harness.session().state() == passport::LinkState::Bound);

  harness.session().handleFrame("{\"v\":1,\"t\":\"bogus\",\"m\":\"m-3\"}", 2200);
  CHECK(harness.session().state() == passport::LinkState::Fault);
  CHECK(harness.disconnects() == 1);
}

void testSessionCountsPeerErrorsTowardFaultLimit() {
  SessionHarness harness;
  bindSession(harness);

  harness.session().handleFrame("{\"v\":1,\"t\":\"err\",\"m\":\"m-1\"}", 2000);
  harness.session().handleFrame("{\"v\":1,\"t\":\"err\",\"m\":\"m-2\"}", 2100);
  CHECK(harness.session().state() == passport::LinkState::Bound);

  harness.session().handleFrame("{\"v\":1,\"t\":\"err\",\"m\":\"m-3\"}", 2200);
  CHECK(harness.session().state() == passport::LinkState::Fault);
  CHECK(harness.disconnects() == 1);
}

void testSessionResetReturnsToIdle() {
  SessionHarness harness;
  bindSession(harness);
  harness.session().reset();

  CHECK(harness.session().state() == passport::LinkState::Idle);
}

}  // namespace

int main() {
  testFramerSplitsOnTerminator();
  testFramerIgnoresEmptyLines();
  testFramerReassemblesSplitFrame();
  testFramerRejectsOversizedFrame();
  testFramerDropsPartialFrameOnTimeout();
  testFramerResetClearsBuffer();

  testSessionRejectsMtuBelowMinimum();
  testSessionAcceptsMinimumMtu();
  testSessionBindsOnHello();
  testSessionRejectsUnsupportedProtocolVersion();
  testSessionRejectsHelloWithoutCommonProtocol();
  testSessionRejectsFrameWithoutMessageId();
  testSessionRejectsMalformedJson();
  testSessionTimesOutWaitingForHello();
  testSessionRequiresHelloBeforeResult();
  testSessionAcceptsValidResultShow();
  testSessionRejectsDisallowedResultKind();
  testSessionEnforcesHeadlineLength();
  testSessionCountsUtf8CharactersNotBytes();
  testSessionEnforcesLineCountAndLength();
  testSessionEnforcesTtlRange();
  testSessionRejectsSecondResultWhileShowing();
  testSessionReturnsToBoundAfterTtlExpires();
  testSessionAnswersPingWithPong();
  testSessionRejectsUnknownMessageType();
  testSessionFaultsAfterThreeProtocolErrors();
  testSessionCountsPeerErrorsTowardFaultLimit();
  testSessionResetReturnsToIdle();

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
