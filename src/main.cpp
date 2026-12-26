// M5StickS3 gateway firmware (draft):
//   Passport (BLE GATT server, device-link-v1) <-- BLE central --> M5 gateway
//   M5 gateway <-- Wi-Fi HTTPS --> 106 (jobfair passport view endpoint)
//
// The gateway speaks the companion side of device-link-v1: it connects to a
// badge, sends hello, waits for hello_ack, fetches a view from 106 and pushes
// result_show to the badge. Without Wi-Fi or 106 it still completes the BLE
// leg and pushes an explicit degraded result_show so the badge shows offline
// rather than pretending to be live.

#include <Arduino.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <NimBLEDevice.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "link/LinkFramer.h"

namespace {

constexpr const char* kGatewayFw = "m5-gateway/0.1.0";
constexpr const char* kPassportServiceUuid = "f037f70b-31a1-4734-864f-bf17913f39bc";
constexpr const char* kPassportRxUuid = "0c289b39-d3e3-46e2-99e0-a8f1f5a0d555";
constexpr const char* kPassportTxUuid = "02536e6f-96a2-4efb-91ae-d133d27a084e";
constexpr uint32_t kHelloTimeoutMs = 10000;
constexpr uint32_t kPingIntervalMs = 10000;

#ifndef GATEWAY_WIFI_SSID
#define GATEWAY_WIFI_SSID ""
#endif
#ifndef GATEWAY_WIFI_PASS
#define GATEWAY_WIFI_PASS ""
#endif

enum class GatewayState {
  kScanning,
  kConnecting,
  kHello,
  kBound,
  kError,
};

struct GatewayView {
  std::string kind = "jobfair.checkin";
  std::string status = "degraded";
  std::string headline;
  std::vector<std::string> lines;
  uint32_t ttlSeconds = 60;
};

passport::LinkFramer g_framer;
Preferences g_prefs;
NimBLEClient* g_client = nullptr;
NimBLERemoteCharacteristic* g_rx = nullptr;
NimBLERemoteCharacteristic* g_tx = nullptr;
NimBLEScan* g_scan = nullptr;

std::mutex g_rxMutex;
std::vector<uint8_t> g_rxPending;
std::string g_targetAddress;
std::atomic<bool> g_disconnected{false};
std::atomic<bool> g_scanResult{false};

GatewayState g_state = GatewayState::kScanning;
std::string g_peerShortId;
std::string g_peerFw;
std::string g_wifiSsid;
std::string g_wifiPass;
std::string g_lastInfo = "starting";
uint32_t g_stateAtMs = 0;
uint32_t g_lastPingAtMs = 0;
uint32_t g_nextScanAtMs = 0;
uint32_t g_nextRefreshAtMs = 0;
uint32_t g_boundAtMs = 0;
uint32_t g_resultUntilMs = 0;
uint32_t g_msgSeq = 0;
bool g_errorReported = false;
bool g_viewSent = false;
bool g_wifiWasConnected = false;
bool g_paused = false;

void drawHeader(const char* label) {
  M5.Display.fillRect(0, 0, M5.Display.width(), 22, TFT_DARKGREEN);
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREEN);
  M5.Display.setCursor(4, 7);
  M5.Display.printf("M5 GATEWAY  %s", label);
}

const char* stateLabel(GatewayState state) {
  switch (state) {
    case GatewayState::kScanning: return "SCANNING";
    case GatewayState::kConnecting: return "CONNECTING";
    case GatewayState::kHello: return "HELLO";
    case GatewayState::kBound: return "BOUND";
    case GatewayState::kError: return "ERROR";
    default: return "?";
  }
}

void drawStatus(const char* title, const char* line1, const char* line2,
                const char* footer) {
  M5.Display.fillScreen(TFT_BLACK);
  drawHeader(stateLabel(g_state));
  M5.Display.setTextColor(TFT_GREEN, TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(6, 38);
  M5.Display.printf("%s", title);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(1);
  M5.Display.setCursor(6, 78);
  M5.Display.printf("%s", line1);
  M5.Display.setCursor(6, 96);
  M5.Display.printf("%s", line2);
  M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  M5.Display.setCursor(6, M5.Display.height() - 28);
  M5.Display.printf("%s", footer);
}

void drawState() {
  const bool wifiOk = WiFi.status() == WL_CONNECTED;
  const char* wifi = wifiOk ? "wifi ok" : "wifi offline";
  switch (g_state) {
    case GatewayState::kScanning:
      drawStatus("SCAN", "looking for Passport", wifi,
                 g_lastInfo.empty() ? "waiting for badge" : g_lastInfo.c_str());
      break;
    case GatewayState::kConnecting:
      drawStatus("LINK", "connecting", g_targetAddress.c_str(), wifi);
      break;
    case GatewayState::kHello:
      drawStatus("HELLO", "waiting for hello_ack", wifi, "device-link-v1");
      break;
    case GatewayState::kBound:
      drawStatus("READY", g_peerShortId.empty() ? "-" : g_peerShortId.c_str(),
                 wifi, g_lastInfo.c_str());
      break;
    case GatewayState::kError:
    default:
      drawStatus("FAULT", "link error", wifi,
                 g_lastInfo.empty() ? "retrying" : g_lastInfo.c_str());
      break;
  }
}

void setState(GatewayState next) {
  g_state = next;
  g_stateAtMs = millis();
  drawState();
}

std::string maskSecrets(const std::string& text) {
  return text;
}

void logLine(const std::string& text) {
  Serial.printf("[gw] %s\n", maskSecrets(text).c_str());
}

std::string nextMessageId() {
  g_msgSeq++;
  return "gw-" + std::to_string(g_msgSeq);
}

size_t utf8Length(const std::string& text) {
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

bool sendFrame(const std::string& frame) {
  if (g_client == nullptr || !g_client->isConnected() || g_rx == nullptr) {
    logLine("send skipped: not connected");
    return false;
  }
  std::string wire = frame;
  if (wire.empty() || wire.back() != '\n') {
    wire.push_back('\n');
  }
  const bool ok =
      g_rx->writeValue(reinterpret_cast<const uint8_t*>(wire.data()),
                       wire.size(), true);
  if (!ok) {
    logLine("write failed");
  }
  return ok;
}

void sendHello() {
  const std::string id = nextMessageId();
  const std::string frame =
      std::string("{\"v\":1,\"t\":\"hello\",\"m\":\"") + id +
      "\",\"d\":{\"proto\":[1],\"client\":\"" + kGatewayFw + "\"}}";
  logLine("tx hello " + id);
  sendFrame(frame);
  g_lastPingAtMs = millis();
}

void sendPing() {
  const std::string id = nextMessageId();
  const std::string frame =
      std::string("{\"v\":1,\"t\":\"ping\",\"m\":\"") + id + "\",\"d\":{}}";
  sendFrame(frame);
  g_lastPingAtMs = millis();
}

void sendResult(const GatewayView& view) {
  const std::string id = nextMessageId();
  JsonDocument doc;
  doc["v"] = 1;
  doc["t"] = "result_show";
  doc["m"] = id;
  JsonObject d = doc["d"].to<JsonObject>();
  d["kind"] = view.kind;
  d["status"] = view.status;
  d["headline"] = truncateUtf8(view.headline, 24);
  JsonArray lines = d["lines"].to<JsonArray>();
  for (size_t i = 0; i < view.lines.size() && i < 3; i++) {
    lines.add(truncateUtf8(view.lines[i], 20));
  }
  d["ttl_s"] = view.ttlSeconds < 30 ? 30u
                                     : (view.ttlSeconds > 600 ? 600u
                                                              : view.ttlSeconds);
  std::string frame;
  serializeJson(doc, frame);
  logLine("tx result_show " + frame);
  sendFrame(frame);
  g_viewSent = true;
}

bool parseResultView(const std::string& body, GatewayView& out) {
  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    return false;
  }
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
  for (JsonVariant line : doc["lines"].as<JsonArray>()) {
    const char* value = line | "";
    if (value != nullptr) out.lines.push_back(value);
  }
  out.ttlSeconds = doc["ttl_s"] | 60;
  // Looma's empty-state payload has status="empty" and lines=[]; that is a
  // valid live response and must not be replaced by the degraded fallback.
  return true;
}

bool httpGet(const std::string& url, std::string& body, int& code) {
  if (WiFi.status() != WL_CONNECTED) {
    code = -1;
    return false;
  }
  WiFiClientSecure secure;
  // Prototype only: 106 uses a public certificate; pin/CA validation is a
  // release item. The payload contains only the short_id lookup key.
  secure.setInsecure();
  HTTPClient http;
  http.setConnectTimeout(4000);
  http.setTimeout(4000);
  if (!http.begin(secure, String(url.c_str()))) {
    code = -2;
    return false;
  }
  code = http.GET();
  if (code == 200) {
    body = http.getString().c_str();
  }
  http.end();
  return code == 200;
}

bool fetchViewFrom106(const std::string& shortId, GatewayView& out) {
  const std::string base = "https://api.szbolent.com";
  std::string body;
  int code = 0;
  const std::string viewUrl =
      base + "/v1/jobfair/passport/view?short_id=" + shortId;
  if (httpGet(viewUrl, body, code)) {
    if (parseResultView(body, out)) {
      g_lastInfo = "106 view ok";
      return true;
    }
  }
  logLine("passport/view code=" + std::to_string(code));
  const std::string legacyUrl =
      base + "/v1/device-link/result?kind=jobfair.checkin&short_id=" + shortId;
  if (httpGet(legacyUrl, body, code)) {
    if (parseResultView(body, out)) {
      g_lastInfo = "106 result ok";
      return true;
    }
  }
  logLine("device-link/result code=" + std::to_string(code));
  return false;
}

GatewayView buildDegradedView(const std::string& shortId) {
  GatewayView view;
  view.kind = "jobfair.checkin";
  view.status = "degraded";
  view.headline = "PASSPORT-" + shortId;
  view.lines.push_back("M5 gateway online");
  view.lines.push_back("106 view unavailable");
  view.ttlSeconds = 60;
  return view;
}

void pushViewForPeer() {
  if (g_peerShortId.empty()) return;
  if (WiFi.status() != WL_CONNECTED && millis() - g_boundAtMs < 15000) {
    g_lastInfo = "waiting for wifi";
    g_nextRefreshAtMs = millis() + 1000;
    drawState();
    return;
  }
  GatewayView view;
  if (!fetchViewFrom106(g_peerShortId, view)) {
    view = buildDegradedView(g_peerShortId);
    view.ttlSeconds = 30;
  }
  sendResult(view);
  g_resultUntilMs = millis() + view.ttlSeconds * 1000;
  // device-link-v1 rejects a new result_show while the badge is still
  // showing the previous one (BUSY); wait past the TTL before refreshing.
  g_nextRefreshAtMs = millis() + (view.ttlSeconds + 5) * 1000;
  drawState();
}

void resetLinkState() {
  g_framer.reset();
  g_peerShortId.clear();
  g_peerFw.clear();
  g_viewSent = false;
  g_lastInfo = "disconnected";
}

class ClientCallbacks : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient* pClient) override {
    (void)pClient;
    g_disconnected.store(true);
  }
};

class ScanCallbacks : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice* device) override {
    if (device == nullptr) return;
    const std::string name = device->getName();
    const bool looksLikePassport =
        name.rfind("Passport-", 0) == 0 ||
        device->isAdvertisingService(NimBLEUUID(kPassportServiceUuid));
    if (!looksLikePassport) return;
    g_targetAddress = device->getAddress().toString();
    g_scanResult.store(true);
    if (g_scan != nullptr) g_scan->stop();
  }
};

ClientCallbacks g_clientCallbacks;
ScanCallbacks g_scanCallbacks;

void connectToBadge(const std::string& address) {
  setState(GatewayState::kConnecting);
  g_lastInfo = "starting client";
  g_client = NimBLEDevice::createClient();
  if (g_client == nullptr) {
    g_lastInfo = "createClient failed";
    setState(GatewayState::kError);
    return;
  }
  g_client->setClientCallbacks(&g_clientCallbacks, false);
  g_client->setConnectTimeout(6);
  logLine("connecting to " + address);
  if (!g_client->connect(NimBLEAddress(address))) {
    logLine("connect failed");
    NimBLEDevice::deleteClient(g_client);
    g_client = nullptr;
    g_lastInfo = "connect failed";
    setState(GatewayState::kError);
    g_nextScanAtMs = millis() + 1000;
    return;
  }
  logLine("connected mtu=" + std::to_string(g_client->getMTU()));
  NimBLERemoteService* service =
      g_client->getService(NimBLEUUID(kPassportServiceUuid));
  if (service == nullptr) {
    g_lastInfo = "service missing";
    logLine("passport service missing");
    g_client->disconnect();
    return;
  }
  g_rx = service->getCharacteristic(NimBLEUUID(kPassportRxUuid));
  g_tx = service->getCharacteristic(NimBLEUUID(kPassportTxUuid));
  if (g_rx == nullptr || g_tx == nullptr) {
    g_lastInfo = "characteristic missing";
    logLine("passport characteristic missing");
    g_client->disconnect();
    return;
  }
  if (!g_tx->subscribe(true, [](NimBLERemoteCharacteristic* chr,
                                uint8_t* data, size_t len, bool notify) {
        (void)chr;
        (void)notify;
        if (data == nullptr || len == 0) return;
        std::lock_guard<std::mutex> lock(g_rxMutex);
        g_rxPending.insert(g_rxPending.end(), data, data + len);
      })) {
    g_lastInfo = "subscribe failed";
    logLine("subscribe failed");
    g_client->disconnect();
    return;
  }
  logLine("subscribed tx");
  g_peerShortId.clear();
  g_framer.reset();
  sendHello();
  setState(GatewayState::kHello);
}

void handleFrame(const std::string& frame) {
  logLine("rx " + frame);
  JsonDocument doc;
  if (deserializeJson(doc, frame) != DeserializationError::Ok) {
    logLine("bad json");
    return;
  }
  const char* type = doc["t"] | "";
  if (std::strcmp(type, "hello_ack") == 0) {
    const char* shortId = doc["d"]["short_id"] | "";
    const char* fw = doc["d"]["fw"] | "";
    if (shortId[0] == '\0') {
      g_lastInfo = "hello_ack missing short_id";
      logLine(g_lastInfo);
      return;
    }
    g_peerShortId = shortId;
    g_peerFw = fw;
    g_boundAtMs = millis();
    g_lastInfo = "bound " + g_peerShortId;
    setState(GatewayState::kBound);
    logLine("bound peer=" + g_peerShortId + " fw=" + g_peerFw);
    pushViewForPeer();
  } else if (std::strcmp(type, "result_ack") == 0) {
    logLine("result_ack shown=" + std::string(doc["d"]["shown"] | false ? "1" : "0"));
  } else if (std::strcmp(type, "pong") == 0) {
    logLine("pong");
  } else if (std::strcmp(type, "err") == 0) {
    const std::string code = doc["d"]["code"] | "";
    logLine("peer err: " + code);
    if (code == "BUSY" && g_resultUntilMs > millis()) {
      g_nextRefreshAtMs = g_resultUntilMs + 1000;
    }
  }
}

void setupWifi() {
  g_wifiSsid = g_prefs.getString("wifi_ssid", "").c_str();
  g_wifiPass = g_prefs.getString("wifi_pass", "").c_str();
  if (g_wifiSsid.empty()) g_wifiSsid = GATEWAY_WIFI_SSID;
  if (g_wifiPass.empty()) g_wifiPass = GATEWAY_WIFI_PASS;
  if (g_wifiSsid.empty()) {
    logLine("wifi credentials missing; send 'wifi <ssid> <pass>' on serial");
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.begin(g_wifiSsid.c_str(), g_wifiPass.c_str());
  logLine("wifi connecting ssid=" + g_wifiSsid);
}

void handleSerialConfig() {
  static std::string line;
  while (Serial.available() > 0) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\r') continue;
    if (c != '\n') {
      line.push_back(c);
      if (line.size() > 160) line.clear();
      continue;
    }
    if (line.rfind("wifi ", 0) == 0) {
      const size_t split = line.find(' ', 5);
      if (split != std::string::npos) {
        const std::string ssid = line.substr(5, split - 5);
        const std::string pass = line.substr(split + 1);
        g_prefs.putString("wifi_ssid", ssid.c_str());
        g_prefs.putString("wifi_pass", pass.c_str());
        logLine("wifi saved; reconnecting");
        WiFi.disconnect();
        g_wifiSsid = ssid;
        g_wifiPass = pass;
        WiFi.begin(g_wifiSsid.c_str(), g_wifiPass.c_str());
      }
    } else if (line == "status") {
      logLine("state=" + std::string(stateLabel(g_state)) + " peer=" +
              g_peerShortId + " wifi=" +
              std::to_string(WiFi.status()) + " info=" + g_lastInfo);
    } else if (line == "refresh") {
      pushViewForPeer();
    } else if (line == "pause") {
      g_paused = true;
      logLine("paused: releasing badge link");
      if (g_client != nullptr) {
        if (g_client->isConnected()) g_client->disconnect();
        NimBLEDevice::deleteClient(g_client);
        g_client = nullptr;
      }
      g_rx = nullptr;
      g_tx = nullptr;
      g_peerShortId.clear();
      g_framer.reset();
      g_lastInfo = "paused";
      g_state = GatewayState::kError;
      drawState();
    } else if (line == "resume") {
      g_paused = false;
      g_lastInfo = "resumed";
      g_state = GatewayState::kScanning;
      g_nextScanAtMs = millis();
      drawState();
      logLine("resumed");
    }
    line.clear();
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  g_prefs.begin("passport", false);

  auto cfg = M5.config();
  cfg.clear_display = true;
  M5.begin(cfg);
  M5.Display.setBrightness(128);
  M5.Display.fillScreen(TFT_BLACK);

  NimBLEDevice::init("M5Gateway");

  g_framer.setFrameCallback([](const std::string& frame) { handleFrame(frame); });
  g_framer.setErrorCallback([](const char* code) {
    logLine(std::string("codec error: ") + (code == nullptr ? "" : code));
  });

  g_scan = NimBLEDevice::getScan();
  g_scan->setAdvertisedDeviceCallbacks(&g_scanCallbacks, false);
  g_scan->setActiveScan(true);
  g_scan->setInterval(45);
  g_scan->setWindow(30);

  setupWifi();
  setState(GatewayState::kScanning);
  logLine("gateway ready");
}

void loop() {
  M5.update();
  handleSerialConfig();

  if (M5.BtnA.wasPressed()) {
    logLine("BtnA: reconnect");
    if (g_client != nullptr) {
      if (g_client->isConnected()) g_client->disconnect();
      NimBLEDevice::deleteClient(g_client);
      g_client = nullptr;
    }
    g_rx = nullptr;
    g_tx = nullptr;
    g_peerShortId.clear();
    g_framer.reset();
    setState(GatewayState::kScanning);
    g_nextScanAtMs = millis();
  }
  if (M5.BtnB.wasPressed()) {
    logLine("BtnB: refresh view");
    pushViewForPeer();
  }

  if (g_disconnected.exchange(false)) {
    logLine("disconnected");
    resetLinkState();
    if (g_client != nullptr) {
      NimBLEDevice::deleteClient(g_client);
      g_client = nullptr;
    }
    g_rx = nullptr;
    g_tx = nullptr;
    g_peerShortId.clear();
    g_state = GatewayState::kScanning;
    g_nextScanAtMs = millis() + 500;
    drawState();
  }

  {
    std::vector<uint8_t> batch;
    {
      std::lock_guard<std::mutex> lock(g_rxMutex);
      if (!g_rxPending.empty()) batch.swap(g_rxPending);
    }
    if (!batch.empty()) {
      g_framer.push(batch.data(), batch.size(), millis());
    }
  }
  g_framer.poll(millis());

  if (g_state == GatewayState::kHello &&
      millis() - g_stateAtMs >= kHelloTimeoutMs) {
    logLine("hello timeout");
    g_lastInfo = "hello timeout";
    if (g_client != nullptr && g_client->isConnected()) g_client->disconnect();
  }

  const bool wifiNow = WiFi.status() == WL_CONNECTED;
  if (wifiNow != g_wifiWasConnected) {
    g_wifiWasConnected = wifiNow;
    std::string wifiMsg =
        std::string("wifi ") + (wifiNow ? "connected" : "lost");
    if (wifiNow) {
      wifiMsg += " ip=" + std::string(WiFi.localIP().toString().c_str());
    }
    logLine(wifiMsg);
    if (wifiNow && g_state == GatewayState::kBound) {
      g_lastInfo = "wifi ready";
      g_nextRefreshAtMs = millis() + 1000;
      drawState();
    }
  }

  if (g_state == GatewayState::kBound) {
    if (g_client == nullptr || !g_client->isConnected()) {
      g_disconnected.store(true);
    } else {
      if (millis() - g_lastPingAtMs >= kPingIntervalMs) {
        sendPing();
      }
      if (g_nextRefreshAtMs != 0 && millis() >= g_nextRefreshAtMs) {
        g_nextRefreshAtMs = 0;
        pushViewForPeer();
      }
    }
  }

  if (!g_paused &&
      (g_state == GatewayState::kScanning || g_state == GatewayState::kError) &&
      !g_scanResult.load() && millis() >= g_nextScanAtMs) {
    g_scanResult.store(false);
    g_targetAddress.clear();
    if (g_scan != nullptr && !g_scan->isScanning()) {
      g_scan->start(2, false);
    }
    if (g_scanResult.load() && !g_targetAddress.empty()) {
      g_scanResult.store(false);
      connectToBadge(g_targetAddress);
    } else if (g_state == GatewayState::kScanning) {
      g_nextScanAtMs = millis() + 200;
    } else {
      g_nextScanAtMs = millis() + 1500;
      setState(GatewayState::kScanning);
    }
  }

  static uint32_t lastLogAt = 0;
  if (millis() - lastLogAt >= 5000) {
    lastLogAt = millis();
    logLine(std::string("status state=") + stateLabel(g_state) + " peer=" +
            g_peerShortId + " wifi=" + std::to_string(WiFi.status()) +
            " heap=" + std::to_string(static_cast<unsigned>(ESP.getFreeHeap())));
  }
  delay(10);
}
