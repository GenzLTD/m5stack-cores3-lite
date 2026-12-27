#include "LinkSession.h"

#include "LinkFramer.h"

#include <cstring>

namespace passport {
namespace {

constexpr const char* kErrProtoUnsupported = "PROTO_UNSUPPORTED";
constexpr const char* kErrMtuTooSmall = "MTU_TOO_SMALL";
constexpr const char* kErrFrameTooLarge = "FRAME_TOO_LARGE";
constexpr const char* kErrBadJson = "BAD_JSON";
constexpr const char* kErrUnknownType = "UNKNOWN_TYPE";
constexpr const char* kErrNotReady = "NOT_READY";
constexpr const char* kErrBusy = "BUSY";

bool isResultKindAllowed(const std::string& kind) {
  return kind == "jobfair.checkin" || kind == "jobfair.nearby" ||
         kind == "device.status";
}

}  // namespace

LinkSession::LinkSession(std::string fwVersion, std::string shortId,
                         std::string entryUrl, ScreenSpec screen, int keys,
                         bool psram)
    : fwVersion_(std::move(fwVersion)),
      entryUrl_(std::move(entryUrl)),
      screen_(screen),
      keys_(keys),
      psram_(psram) {
  peer_.fw = fwVersion_;
  peer_.shortId = std::move(shortId);
  peer_.entryUrl = entryUrl_;
  peer_.screen = screen_;
  peer_.keys = keys_;
  peer_.psram = psram_;
}

void LinkSession::onConnected(uint32_t nowMs) {
  faults_ = 0;
  seq_ = 0;
  connectedAtMs_ = nowMs;
  showUntilMs_ = 0;
  setState(LinkState::Connected);
  if (mtu_ < kMinMtu) {
    sendErr(kErrMtuTooSmall, "mtu=" + std::to_string(mtu_), "");
  }
}

void LinkSession::onDisconnected() {
  faults_ = 0;
  seq_ = 0;
  showUntilMs_ = 0;
  setState(LinkState::Idle);
}

void LinkSession::setMtu(uint16_t mtu) {
  mtu_ = mtu;
}

void LinkSession::handleFrame(const std::string& frame, uint32_t nowMs) {
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, frame);
  if (err) {
    fail(kErrBadJson, err.c_str(), "", nowMs);
    return;
  }

  const int v = doc["v"] | 0;
  const char* typeRaw = doc["t"] | "";
  const char* idRaw = doc["m"] | "";
  const std::string type = typeRaw == nullptr ? "" : typeRaw;
  const std::string id = idRaw == nullptr ? "" : idRaw;

  if (v != kProtoVersion) {
    fail(kErrProtoUnsupported, "v=" + std::to_string(v), id, nowMs);
    return;
  }
  if (id.empty()) {
    fail(kErrBadJson, "missing m", "", nowMs);
    return;
  }
  if (type == "hello") {
    parseHello(doc, id);
    return;
  }
  if (state_ == LinkState::Connected || state_ == LinkState::Idle ||
      state_ == LinkState::Fault) {
    fail(kErrNotReady, "hello required", id, nowMs);
    return;
  }
  if (type == "result_show") {
    handleResultShow(doc, id, nowMs);
    return;
  }
  if (type == "ping") {
    sendPong(id);
    return;
  }
  if (type == "err") {
    faults_++;
    if (faults_ >= kMaxFaults) {
      setState(LinkState::Fault);
      if (onDisconnect_) {
        onDisconnect_();
      }
    }
    return;
  }
  fail(kErrUnknownType, type, id, nowMs);
}

void LinkSession::handleCodecError(const char* code, uint32_t nowMs) {
  if (code == nullptr) {
    code = kErrFrameTooLarge;
  }
  fail(code, "frame rejected", "", nowMs);
}

bool LinkSession::parseHello(JsonDocument& doc, const std::string& id) {
  if (state_ != LinkState::Connected) {
    fail(kErrNotReady, "already bound", id, millis());
    return false;
  }
  bool match = false;
  // Bind the array to a local first: doc["d"]["proto"] yields a temporary
  // MemberProxy, and iterating over it directly leaves the loop variable
  // referring to that temporary (-Wdangling-reference).
  const JsonArray protos = doc["d"]["proto"].as<JsonArray>();
  for (JsonVariant value : protos) {
    if (value.as<int>() == kProtoVersion) {
      match = true;
    }
  }
  if (!match) {
    fail(kErrProtoUnsupported, "no common proto", id, millis());
    return false;
  }
  sendHelloAck(id);
  setState(LinkState::Bound);
  return true;
}

void LinkSession::handleResultShow(JsonDocument& doc, const std::string& id,
                                   uint32_t nowMs) {
  if (state_ == LinkState::Showing) {
    fail(kErrBusy, "still showing", id, nowMs);
    return;
  }
  if (state_ != LinkState::Bound) {
    fail(kErrNotReady, "not bound", id, nowMs);
    return;
  }

  ResultShow result;
  JsonObject payload = doc["d"].as<JsonObject>();
  const char* kind = payload["kind"] | "";
  const char* status = payload["status"] | "";
  const char* headline = payload["headline"] | "";
  result.kind = kind == nullptr ? "" : kind;
  result.status = status == nullptr ? "" : status;
  result.headline = headline == nullptr ? "" : headline;
  result.ttlSeconds = payload["ttl_s"] | 0;
  const JsonArray lines = payload["lines"].as<JsonArray>();
  for (JsonVariant line : lines) {
    const char* value = line | "";
    result.lines.push_back(value == nullptr ? "" : value);
  }

  if (!isResultKindAllowed(result.kind)) {
    fail(kErrBadJson, "kind not allowed", id, nowMs);
    return;
  }
  const size_t headlineChars = utf8Length(result.headline);
  if (headlineChars == 0 || headlineChars > kHeadlineMaxChars) {
    fail(kErrBadJson, "headline length", id, nowMs);
    return;
  }
  if (result.lines.size() > kMaxLines) {
    fail(kErrBadJson, "too many lines", id, nowMs);
    return;
  }
  for (const std::string& line : result.lines) {
    if (utf8Length(line) > kLineMaxChars) {
      fail(kErrBadJson, "line too long", id, nowMs);
      return;
    }
  }
  if (result.ttlSeconds < kTtlMinSeconds ||
      result.ttlSeconds > kTtlMaxSeconds) {
    fail(kErrBadJson, "ttl out of range", id, nowMs);
    return;
  }

  const bool shown = onResult_ ? onResult_(result) : false;
  sendResultAck(id, shown);
  if (shown) {
    showUntilMs_ = nowMs + static_cast<uint32_t>(result.ttlSeconds) * 1000u;
    setState(LinkState::Showing);
  }
}

void LinkSession::tick(uint32_t nowMs) {
  if (state_ == LinkState::Connected &&
      static_cast<uint32_t>(nowMs - connectedAtMs_) >= kHelloTimeoutMs) {
    setState(LinkState::Fault);
    if (onDisconnect_) {
      onDisconnect_();
    }
    return;
  }
  if (state_ == LinkState::Showing &&
      static_cast<int32_t>(nowMs - showUntilMs_) >= 0) {
    setState(LinkState::Bound);
  }
}

void LinkSession::reset() {
  faults_ = 0;
  seq_ = 0;
  showUntilMs_ = 0;
  setState(LinkState::Idle);
}

void LinkSession::setState(LinkState next) {
  if (state_ == next) {
    return;
  }
  state_ = next;
  if (onState_) {
    onState_(next);
  }
}

void LinkSession::fail(const char* code, const std::string& message,
                       const std::string& id, uint32_t nowMs) {
  sendErr(code, message, id);
  if (std::strcmp(code, kErrProtoUnsupported) == 0) {
    setState(LinkState::Fault);
    if (onDisconnect_) {
      onDisconnect_();
    }
    return;
  }
  faults_++;
  if (faults_ >= kMaxFaults) {
    setState(LinkState::Fault);
    if (onDisconnect_) {
      onDisconnect_();
    }
  }
}

void LinkSession::sendErr(const char* code, const std::string& message,
                          const std::string& id) {
  const std::string messageId = id.empty() ? nextMessageId() : id;
  JsonDocument doc;
  doc["v"] = kProtoVersion;
  doc["t"] = "err";
  doc["m"] = messageId;
  JsonObject payload = doc["d"].to<JsonObject>();
  payload["code"] = code;
  payload["msg"] = message;
  std::string out;
  serializeJson(doc, out);
  sendFrame(out);
}

void LinkSession::sendHelloAck(const std::string& id) {
  JsonDocument doc;
  doc["v"] = kProtoVersion;
  doc["t"] = "hello_ack";
  doc["m"] = id;
  JsonObject payload = doc["d"].to<JsonObject>();
  payload["proto"].to<JsonArray>().add(kProtoVersion);
  payload["fw"] = peer_.fw;
  payload["short_id"] = peer_.shortId;
  payload["entry_url"] = peer_.entryUrl;
  JsonObject screen = payload["screen"].to<JsonObject>();
  screen["w"] = screen_.width;
  screen["h"] = screen_.height;
  payload["keys"] = keys_;
  payload["psram"] = psram_;
  std::string out;
  serializeJson(doc, out);
  sendFrame(out);
}

void LinkSession::sendResultAck(const std::string& id, bool shown) {
  JsonDocument doc;
  doc["v"] = kProtoVersion;
  doc["t"] = "result_ack";
  doc["m"] = id;
  doc["d"].to<JsonObject>()["shown"] = shown;
  std::string out;
  serializeJson(doc, out);
  sendFrame(out);
}

void LinkSession::sendPong(const std::string& id) {
  JsonDocument doc;
  doc["v"] = kProtoVersion;
  doc["t"] = "pong";
  doc["m"] = id;
  doc["d"].to<JsonObject>();
  std::string out;
  serializeJson(doc, out);
  sendFrame(out);
}

void LinkSession::sendFrame(const std::string& text) {
  if (!onSend_) {
    return;
  }
  std::string frame = text;
  frame.push_back(static_cast<char>(kFrameTerminator));
  onSend_(frame);
}

std::string LinkSession::nextMessageId() {
  seq_ = (seq_ + 1u) & 0xFFFFFFFFu;
  return makeMessageId(seq_);
}

std::string LinkSession::makeMessageId(uint32_t value) {
  char buffer[9] = {0};
  snprintf(buffer, sizeof(buffer), "%08x", static_cast<unsigned>(value));
  return std::string(buffer);
}

size_t LinkSession::utf8Length(const std::string& text) {
  size_t count = 0;
  for (size_t i = 0; i < text.size(); i++) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if ((c & 0xC0) != 0x80) {
      count++;
    }
  }
  return count;
}

bool LinkSession::validShortId(const std::string& text) {
  if (text.size() < 4 || text.size() > 32) {
    return false;
  }
  for (size_t i = 0; i < text.size(); i++) {
    const char c = text[i];
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                    (c >= 'A' && c <= 'Z');
    if (!ok) {
      return false;
    }
  }
  return true;
}

}  // namespace passport
