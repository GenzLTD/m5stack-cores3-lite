#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>

#include <functional>
#include <string>
#include <vector>

namespace passport {

enum class LinkState { Idle, Connected, Bound, Showing, Fault };

constexpr int kProtoVersion = 1;
constexpr uint16_t kMinMtu = 64;
constexpr uint32_t kHelloTimeoutMs = 10000;
constexpr int kMaxFaults = 3;
constexpr size_t kHeadlineMaxChars = 24;
constexpr size_t kLineMaxChars = 20;
constexpr size_t kMaxLines = 3;
constexpr int kTtlMinSeconds = 30;
constexpr int kTtlMaxSeconds = 600;

struct ScreenSpec {
  int width = 0;
  int height = 0;
};

struct PeerInfo {
  std::string fw;
  std::string shortId;
  std::string entryUrl;
  ScreenSpec screen;
  int keys = 0;
  bool psram = false;
};

struct ResultShow {
  std::string kind;
  std::string status;
  std::string headline;
  std::vector<std::string> lines;
  int ttlSeconds = 0;
};

class LinkSession {
 public:
  using SendCallback = std::function<void(const std::string&)>;
  using StateCallback = std::function<void(LinkState)>;
  using ResultCallback = std::function<bool(const ResultShow&)>;
  using DisconnectCallback = std::function<void()>;

  LinkSession(std::string fwVersion, std::string shortId, std::string entryUrl,
              ScreenSpec screen, int keys, bool psram);

  void setSendCallback(SendCallback cb) { onSend_ = std::move(cb); }
  void setStateCallback(StateCallback cb) { onState_ = std::move(cb); }
  void setResultCallback(ResultCallback cb) { onResult_ = std::move(cb); }
  void setDisconnectCallback(DisconnectCallback cb) {
    onDisconnect_ = std::move(cb);
  }

  void onConnected(uint32_t nowMs);
  void onDisconnected();
  void setMtu(uint16_t mtu);
  void handleFrame(const std::string& frame, uint32_t nowMs);
  void handleCodecError(const char* code, uint32_t nowMs);
  void tick(uint32_t nowMs);
  void reset();

  LinkState state() const { return state_; }
  const PeerInfo& peer() const { return peer_; }
  uint16_t mtu() const { return mtu_; }
  const std::string& shortId() const { return peer_.shortId; }

 private:
  void setState(LinkState next);
  void fail(const char* code, const std::string& message,
            const std::string& id, uint32_t nowMs);
  void sendErr(const char* code, const std::string& message,
               const std::string& id);
  void sendHelloAck(const std::string& id);
  void sendResultAck(const std::string& id, bool shown);
  void sendPong(const std::string& id);
  void sendFrame(const std::string& text);
  std::string nextMessageId();
  static std::string makeMessageId(uint32_t value);
  static size_t utf8Length(const std::string& text);
  static bool validShortId(const std::string& text);
  bool parseHello(JsonDocument& doc, const std::string& id);
  void handleResultShow(JsonDocument& doc, const std::string& id,
                        uint32_t nowMs);

  std::string fwVersion_;
  std::string entryUrl_;
  ScreenSpec screen_;
  int keys_ = 0;
  bool psram_ = false;

  PeerInfo peer_;
  LinkState state_ = LinkState::Idle;
  uint16_t mtu_ = 23;
  uint32_t connectedAtMs_ = 0;
  uint32_t showUntilMs_ = 0;
  int faults_ = 0;
  uint32_t seq_ = 0;

  SendCallback onSend_;
  StateCallback onState_;
  ResultCallback onResult_;
  DisconnectCallback onDisconnect_;
};

}  // namespace passport
