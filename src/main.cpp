// M5StickS3 gateway firmware: multi-badge BLE central + WiFi/106.
//
// Primary path (issue #23 decision):
//   AI Passport (BLE peripheral) <-- BLE central x N --> M5 StickS3 hub
//   M5 hub <-- Wi-Fi HTTPS --> 106 (/v1/jobfair/passport/view)
//
// BLE is only used for badge identity/result_show on this hub path; the badge
// does not run WiFi/ESP-NOW. Up to kMaxPeers badges are tracked as independent
// sessions so a card room can be hosted on M5 later.

#include <Arduino.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <DNSServer.h>
#include <WebServer.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <NimBLEDevice.h>

#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "link/LinkFramer.h"
#include "link/ResultView.h"

using passport::GatewayView;
using passport::parseResultView;

namespace {

constexpr const char* kGatewayFw = "m5-hub/0.3.0";
constexpr const char* kProvisioningApPrefix = "AI-PASSPORT-";
constexpr const char* kPassportServiceUuid = "f037f70b-31a1-4734-864f-bf17913f39bc";
constexpr const char* kPassportRxUuid = "0c289b39-d3e3-46e2-99e0-a8f1f5a0d555";
constexpr const char* kPassportTxUuid = "02536e6f-96a2-4efb-91ae-d133d27a084e";
constexpr uint32_t kHelloTimeoutMs = 10000;
constexpr uint32_t kPingIntervalMs = 10000;
constexpr uint32_t kWifiWaitMs = 15000;
constexpr uint32_t kBleScanDurationSecs = 1;
constexpr uint32_t kBleScanRestartGapMs = 4000;
constexpr int kMaxPeers = 3;

// --- 后端接入地址 ---
// 默认走已备案的生产域名，走 HTTPS。2026-12-30 实测：api.szbolent.com 的 ICP
// 备案已完成，443 从公网直连返回 200 + 业务 JSON，TLS 1.3 握手正常、证书 CN 与
// 该域名一致 ⇒ 不再需要明文绕行。
//
// 历史（保留供对照）：备案未完成期间，腾讯云在源站 IP 的网络层按 SNI 掐断未备案
// 域名的 TLS 握手（80 明文却一律放行），所以当时默认退到 http://106.52.73.17。
// 拦截是**按域名**判定的，不是整台源站被封：同一时刻 api.szbolent.com 放行，
// 而 szbolent.com / tspace.* 仍被掐。
//
// 换场地或换域名时不必重新烧录：串口 `base <url>` 热改并写入 NVS。
constexpr const char* kDefaultBaseUrl = "https://api.szbolent.com";
constexpr const char* kBaseUrlPrefKey = "base_url";
constexpr const char* kEventIdPrefKey = "event_id";
constexpr uint32_t kBoothCacheTtlMs = 60000;

// The hub holds kMaxPeers badge links as BLE central plus one Harmony link as
// BLE peripheral. NimBLE keeps every role in a single host connection pool
// (ble_hs_conn_pool) and a single client list, so that pool has to fit all of
// them at once. The default is 3, which would silently cost one badge link.
// Without this guard an environment that forgets
// -DCONFIG_BT_NIMBLE_MAX_CONNECTIONS still compiles and simply serves fewer
// peers than kMaxPeers promises.
static_assert(NIMBLE_MAX_CONNECTIONS >= kMaxPeers + 1,
              "NimBLE connection pool too small: the hub needs kMaxPeers badge "
              "links plus one Harmony link. Set "
              "-DCONFIG_BT_NIMBLE_MAX_CONNECTIONS=4.");

#ifndef GATEWAY_WIFI_SSID
#define GATEWAY_WIFI_SSID ""
#endif
#ifndef GATEWAY_WIFI_PASS
#define GATEWAY_WIFI_PASS ""
#endif

enum class PeerState {
  kFree = 0,
  kConnecting,
  kHello,
  kBound,
  kDisconnected,
};

struct Peer {
  PeerState state = PeerState::kFree;
  NimBLEClient* client = nullptr;
  NimBLERemoteCharacteristic* rx = nullptr;
  NimBLERemoteCharacteristic* tx = nullptr;
  passport::LinkFramer framer;
  std::string address;
  std::string shortId;
  std::string fw;
  std::vector<uint8_t> rxPending;
  uint32_t stateAtMs = 0;
  uint32_t lastPingAtMs = 0;
  uint32_t nextRefreshAtMs = 0;
  uint32_t boundAtMs = 0;
  uint32_t resultUntilMs = 0;
  uint32_t msgSeq = 0;
  std::string lastInfo;
};

std::array<Peer, kMaxPeers> g_peers;
std::mutex g_dataMutex;
Preferences g_prefs;
NimBLEScan* g_scan = nullptr;
NimBLEServer* g_harmonyServer = nullptr;
NimBLECharacteristic* g_harmonyTx = nullptr;
passport::LinkFramer g_harmonyFramer;
std::string g_harmonyPending;
bool g_harmonyConnected = false;
uint16_t g_harmonyMtu = 23;
uint32_t g_harmonyMsgSeq = 0;
std::string g_wifiSsid;
std::string g_wifiPass;
std::string g_eventId;
GatewayView g_boothCache;
uint32_t g_boothCacheAtMs = 0;
bool g_boothCacheValid = false;
size_t g_boothCacheInputBytes = 0;
size_t g_boothCacheInputCount = 0;
// 待连接的候选队列。
//
// 为什么不能只留一个「最后命中」的单槽变量：
//   1) NimBLE 的扫描回放顺序由地址决定，同一轮扫描里先来后到不可控，
//      单槽变量会被后到的候选直接覆盖掉，先到的候选丢失。
//   2) 后到的候选通常正是**已经连着**的那块牌 —— 它在持续广播、报文最多 ——
//      于是新上电的牌永远被覆盖，永远排不上队。
// 现场表现：hub 只能认领先上电的那几块牌，后上电的牌怎么都连不上。
// 队列 + 去重 + loop 里逐个出队，才能保证每块牌都有机会被认领。
std::mutex g_pendingMutex;
std::deque<std::string> g_pendingTargets;
constexpr size_t kMaxPendingTargets = 16;

// 取数失败后的退避窗口。取数是阻塞的（DNS 解析失败一次 7 秒），
// 不退避的话多块牌各刷一次就能把 BLE 主循环卡掉十几秒，
// 牌侧 keepalive 随之断档。
uint32_t g_lastFetchFailMs = 0;
constexpr uint32_t kFetchFailBackoffMs = 15000;

// 连续传输层失败（DNS 解析不到 / TCP 连不上）到多少就重建 WiFi 租约。
// 实测：设备会卡在「DNS 一直解析失败」的状态里长达半小时，
// 期间后端明明是好的、PC 也能通，只有重新走 DHCP（WiFi.reconnect）
// 才能解开，现场只能靠人工重启 —— 这里做成自愈。
uint32_t g_consecutiveTransportFails = 0;
constexpr uint32_t kWifiRepairAfterFails = 3;
bool g_wifiRepairRequested = false;

// 从 URL 里取主机名（不含端口/路径）。
std::string urlHost(const std::string& url) {
  const size_t scheme = url.find("://");
  if (scheme == std::string::npos) return "";
  const size_t start = scheme + 3;
  const size_t end = url.find_first_of("/:?#", start);
  return url.substr(start, (end == std::string::npos ? url.size() : end) - start);
}
bool g_paused = false;
bool g_wifiWasConnected = false;
bool g_wifiScanPending = false;
uint32_t g_wifiScanStartMs = 0;
uint32_t g_nextScanAtMs = 0;
uint32_t g_lastDisplayAtMs = 0;
DNSServer g_dnsServer;
WebServer g_portalServer(80);
bool g_provisioningActive = false;
bool g_provisioningApOk = false;
bool g_provisioningRebootPending = false;
uint32_t g_provisioningRebootAtMs = 0;
std::string g_provisioningApSsid;
std::vector<String> g_portalNetworks;

void logPeer(int index, const std::string& text) {
  Serial.printf("[gw:%d] %s\n", index, text.c_str());
}

std::string addressSuffix(const std::string& address) {
  if (address.size() <= 5) return address;
  return address.substr(address.size() - 5);
}

// WiFi 状态码的可读名字。Arduino 的 wl_status_t 里 1 是 WL_NO_SSID_AVAIL，
// 很容易被误读成「已连接」——这里把名字直接打出来，避免现场看错。
const char* wifiStatusName(wl_status_t status) {
  switch (status) {
    case WL_IDLE_STATUS:    return "WL_IDLE_STATUS";
    case WL_NO_SSID_AVAIL:  return "WL_NO_SSID_AVAIL";
    case WL_SCAN_COMPLETED: return "WL_SCAN_COMPLETED";
    case WL_CONNECTED:      return "WL_CONNECTED";
    case WL_CONNECT_FAILED: return "WL_CONNECT_FAILED";
    case WL_CONNECTION_LOST:return "WL_CONNECTION_LOST";
    case WL_DISCONNECTED:   return "WL_DISCONNECTED";
    default:                return "UNKNOWN";
  }
}

bool isSavedPeerAddress(const std::string& address) {
  for (int i = 0; i < kMaxPeers; i++) {
    if (g_peers[i].state != PeerState::kFree &&
        g_peers[i].address == address) {
      return true;
    }
  }
  return false;
}

// 扫描回调跑在 NimBLE 主机任务上，loop 跑在 Arduino 任务上，
// 两个任务并发访问队列 —— 读写必须加锁。
void enqueueTarget(const std::string& address) {
  if (address.empty()) return;
  std::lock_guard<std::mutex> lock(g_pendingMutex);
  for (const std::string& item : g_pendingTargets) {
    if (item == address) return;  // 已经在队列里，去重
  }
  if (g_pendingTargets.size() >= kMaxPendingTargets) {
    g_pendingTargets.pop_front();
  }
  g_pendingTargets.push_back(address);
}

bool takeTarget(std::string& out) {
  std::lock_guard<std::mutex> lock(g_pendingMutex);
  if (g_pendingTargets.empty()) return false;
  out = g_pendingTargets.front();
  g_pendingTargets.pop_front();
  return true;
}

int pendingTargetCount() {
  std::lock_guard<std::mutex> lock(g_pendingMutex);
  return static_cast<int>(g_pendingTargets.size());
}

std::vector<std::string> pendingTargetsSnapshot() {
  std::lock_guard<std::mutex> lock(g_pendingMutex);
  return std::vector<std::string>(g_pendingTargets.begin(),
                                  g_pendingTargets.end());
}

int activeCount(PeerState state) {
  int count = 0;
  for (int i = 0; i < kMaxPeers; i++) {
    if (g_peers[i].state == state) count++;
  }
  return count;
}

int connectedPeerCount() {
  int count = 0;
  for (int i = 0; i < kMaxPeers; i++) {
    if (g_peers[i].state == PeerState::kHello ||
        g_peers[i].state == PeerState::kBound) {
      count++;
    }
  }
  return count;
}

int findFreePeer() {
  for (int i = 0; i < kMaxPeers; i++) {
    if (g_peers[i].state == PeerState::kFree) return i;
  }
  return -1;
}

std::string nextMessageId(Peer& peer) {
  peer.msgSeq++;
  return "hub-" + std::to_string(peer.msgSeq);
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

void drawHeader(const char* label) {
  M5.Display.fillRect(0, 0, M5.Display.width(), 22, TFT_DARKGREEN);
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREEN);
  M5.Display.setCursor(4, 7);
  M5.Display.printf("M5 HUB %s", label);
}

String htmlEscape(const String& input) {
  String out;
  out.reserve(input.length() + 8);
  for (size_t i = 0; i < input.length(); ++i) {
    const char c = input[i];
    if (c == '&') {
      out += "&amp;";
    } else if (c == '<') {
      out += "&lt;";
    } else if (c == '>') {
      out += "&gt;";
    } else if (c == '"') {
      out += "&quot;";
    } else if (c == '\'') {
      out += "&#39;";
    } else {
      out += c;
    }
  }
  return out;
}

String buildProvisioningApName() {
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  for (size_t i = 0; i < mac.length(); ++i) {
    char c = mac[i];
    if (c >= 'a' && c <= 'z') mac[i] = static_cast<char>(c - 'a' + 'A');
  }
  const String suffix =
      mac.length() >= 4 ? mac.substring(mac.length() - 4) : String("HUB");
  return String(kProvisioningApPrefix) + suffix;
}

void drawProvisioningScreen() {
  M5.Display.fillScreen(TFT_BLACK);
  drawHeader("WIFI SETUP");
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(4, 30);
  M5.Display.print("Hotspot:");
  M5.Display.setTextColor(TFT_GREEN, TFT_BLACK);
  M5.Display.setCursor(4, 43);
  M5.Display.print(g_provisioningApSsid.c_str());
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(4, 65);
  M5.Display.print("Open browser:");
  M5.Display.setTextColor(TFT_YELLOW, TFT_BLACK);
  M5.Display.setCursor(4, 78);
  M5.Display.print("192.168.4.1");
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setCursor(4, 100);
  M5.Display.print("2.4GHz WiFi only");
  M5.Display.setCursor(4, 114);
  M5.Display.print("Save and reboot");
}

String renderPortalPage(const String& message) {
  String page;
  page.reserve(4096);
  page +=
      "<!doctype html><html><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>AI Passport WiFi</title><style>"
      "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;"
      "margin:0;padding:22px;background:#f4f6f8;color:#17202a}"
      "h1{font-size:22px;margin:0 0 6px}h2{font-size:15px;margin:18px 0 8px}"
      "p{line-height:1.45;color:#4a5568}label{display:block;margin:8px 0 4px;"
      "font-size:14px;font-weight:600}input[type=text],input[type=password]"
      "{width:100%;box-sizing:border-box;padding:12px;border:1px solid #cbd5e0;"
      "border-radius:8px;font-size:16px;margin-bottom:10px}"
      ".net{background:#fff;border-radius:10px;padding:6px 12px;"
      "box-shadow:0 1px 3px rgba(0,0,0,.08)}"
      ".net label{font-weight:400;display:flex;align-items:center;gap:10px;"
      "padding:10px 0;margin:0;border-bottom:1px solid #edf2f7}"
      ".net label:last-child{border-bottom:0}"
      ".net input{width:18px;height:18px}button{width:100%;padding:13px;"
      "border:0;border-radius:8px;background:#0b8f6a;color:#fff;font-size:16px;"
      "font-weight:600;margin-top:12px}.msg{background:#fff7e6;border:1px solid "
      "#f6c56b;border-radius:8px;padding:10px;margin:12px 0}"
      "</style></head><body><h1>AI Passport WiFi</h1>"
      "<p>Choose a 2.4GHz WiFi network and enter its password. The hub will "
      "restart and connect automatically.</p>";
  if (!message.isEmpty()) {
    page += "<div class='msg'>";
    page += htmlEscape(message);
    page += "</div>";
  }
  page += "<h2>Available networks</h2><div class='net'>";
  for (const String& ssid : g_portalNetworks) {
    page += "<label><input type='radio' name='ssid' value='";
    page += htmlEscape(ssid);
    page += "'><span>";
    page += htmlEscape(ssid);
    page += "</span></label>";
  }
  if (g_portalNetworks.empty()) {
    page += "<p>No 2.4GHz networks found. You can enter the SSID manually.</p>";
  }
  page += "</div><form method='post' action='/save'>";
  page += "<label>Other SSID (hidden network)</label>";
  page +=
      "<input type='text' name='manual_ssid' placeholder='SSID' "
      "autocomplete='off'>";
  page += "<label>Password</label>";
  page +=
      "<input type='password' name='pass' placeholder='WiFi password' "
      "autocomplete='off'>";
  page += "<button type='submit'>Save and restart</button></form>";
  page +=
      "<p style='font-size:12px;margin-top:16px'>Only 2.4GHz WiFi is supported. "
      "Keep the phone connected to this hotspot until the save completes; it "
      "has no internet access.</p></body></html>";
  WiFi.scanDelete();
  return page;
}

void handlePortalRoot() {
  g_portalServer.send(200, "text/html; charset=utf-8", renderPortalPage(""));
}

void handlePortalSave() {
  String ssid = g_portalServer.arg("manual_ssid");
  ssid.trim();
  if (ssid.isEmpty()) {
    ssid = g_portalServer.arg("ssid");
    ssid.trim();
  }
  const String pass = g_portalServer.arg("pass");
  if (ssid.isEmpty() || ssid.length() > 32 || pass.length() > 64) {
    g_portalServer.send(400, "text/html; charset=utf-8",
                        renderPortalPage("Please choose a network first."));
    return;
  }
  g_prefs.putString("wifi_ssid", ssid);
  g_prefs.putString("wifi_pass", pass);
  logPeer(-1, "provisioning saved ssid=" + std::string(ssid.c_str()));
  g_portalServer.send(
      200, "text/html; charset=utf-8",
      String("<!doctype html><html><head><meta charset='utf-8'><meta "
             "name='viewport' content='width=device-width,initial-scale=1'>"
             "<title>Saved</title></head><body style='font-family:sans-serif;"
             "padding:24px'><h1>WiFi saved</h1><p>The hub is restarting and "
             "will connect automatically.</p></body></html>"));
  g_provisioningRebootPending = true;
  g_provisioningRebootAtMs = millis() + 1200;
}

void handlePortalNotFound() {
  if (g_portalServer.method() == HTTP_GET) {
    g_portalServer.sendHeader("Location", "http://192.168.4.1/", true);
    g_portalServer.send(302, "text/plain", "");
  } else {
    g_portalServer.send(404, "text/plain", "not found");
  }
}

void startProvisioningPortal() {
  logPeer(-1, "starting provisioning portal");
  WiFi.mode(WIFI_STA);
  const int count = WiFi.scanNetworks();
  g_portalNetworks.clear();
  for (int i = 0; i < count; ++i) {
    const String ssid = WiFi.SSID(i);
    if (ssid.isEmpty()) continue;
    bool duplicate = false;
    for (const String& previous : g_portalNetworks) {
      if (previous == ssid) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) g_portalNetworks.push_back(ssid);
  }
  WiFi.scanDelete();
  WiFi.mode(WIFI_AP);
  const String apName = buildProvisioningApName();
  g_provisioningApSsid = apName.c_str();
  const bool ok = WiFi.softAP(g_provisioningApSsid.c_str());
  g_provisioningApOk = ok;
  logPeer(-1, "provisioning AP " + g_provisioningApSsid +
                  (ok ? " started" : " failed"));
  g_dnsServer.start(53, "*", WiFi.softAPIP());
  g_portalServer.on("/", HTTP_GET, handlePortalRoot);
  g_portalServer.on("/save", HTTP_POST, handlePortalSave);
  g_portalServer.onNotFound(handlePortalNotFound);
  g_portalServer.begin();
  g_provisioningActive = true;
  drawProvisioningScreen();
}

void loopProvisioning() {
  g_dnsServer.processNextRequest();
  g_portalServer.handleClient();
  static uint32_t lastStatusAtMs = 0;
  if (millis() - lastStatusAtMs >= 5000) {
    lastStatusAtMs = millis();
    logPeer(-1, "provisioning AP=" + g_provisioningApSsid +
                    " ok=" + std::to_string(g_provisioningApOk ? 1 : 0) +
                    " mode=" + std::to_string(static_cast<int>(WiFi.getMode())) +
                    " ip=" + std::string(WiFi.softAPIP().toString().c_str()) +
                    " clients=" + std::to_string(WiFi.softAPgetStationNum()) +
                    " heap=" + std::to_string(ESP.getFreeHeap()));
  }
  if (g_provisioningRebootPending && millis() >= g_provisioningRebootAtMs) {
    logPeer(-1, "wifi provisioned; rebooting");
    Serial.flush();
    delay(100);
    ESP.restart();
  }
}

bool sendFrame(Peer& peer, const std::string& frame);

void restartHarmonyAdvertising() {
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  if (advertising == nullptr) return;
  // addServiceUUID appends to the advertised UUID list and is not idempotent.
  // On every Harmony disconnect this function runs, so a plain add would grow
  // the list without bound. Only one copy fits in the 31-byte advertising
  // packet anyway: the second copy no longer fits, the service UUID list is
  // marked incomplete, and the vector keeps growing for the lifetime of the
  // device. This advertising instance belongs to the hub alone -- M5Unified
  // never touches it -- so clearing it first keeps exactly one copy.
  advertising->removeServices();
  advertising->addServiceUUID(kPassportServiceUuid);
  advertising->setName("Passport-HUB1");
  advertising->setScanResponse(true);
  advertising->start();
}

void sendHarmonyFrame(const std::string& frame) {
  if (!g_harmonyConnected || g_harmonyTx == nullptr) return;
  std::string wire = frame;
  if (wire.empty() || wire.back() != '\n') wire.push_back('\n');
  const uint16_t chunkSize =
      g_harmonyMtu > 3 ? static_cast<uint16_t>(g_harmonyMtu - 3) : 20;
  size_t offset = 0;
  while (offset < wire.size()) {
    const size_t remaining = wire.size() - offset;
    const size_t length = remaining < chunkSize ? remaining : chunkSize;
    g_harmonyTx->setValue(
        reinterpret_cast<const uint8_t*>(wire.data() + offset), length);
    g_harmonyTx->notify();
    offset += length;
  }
  logPeer(-1, "tx harmony " + frame.substr(0, 120));
}

void handleHarmonyFrame(const std::string& frame) {
  logPeer(-1, "rx harmony " + frame.substr(0, 160));
  JsonDocument doc;
  if (deserializeJson(doc, frame) != DeserializationError::Ok) return;
  const char* type = doc["t"] | "";
  const char* id = doc["m"] | "";
  if (std::strcmp(type, "hello") == 0) {
    JsonDocument ack;
    ack["v"] = 1;
    ack["t"] = "hello_ack";
    ack["m"] = id;
    JsonObject d = ack["d"].to<JsonObject>();
    JsonArray proto = d["proto"].to<JsonArray>();
    proto.add(1);
    d["fw"] = kGatewayFw;
    d["short_id"] = "HUB1";
    d["entry_url"] = "";
    JsonObject screen = d["screen"].to<JsonObject>();
    screen["w"] = M5.Display.width();
    screen["h"] = M5.Display.height();
    d["keys"] = 2;
    d["psram"] = true;
    std::string out;
    serializeJson(ack, out);
    sendHarmonyFrame(out);
  } else if (std::strcmp(type, "result_show") == 0) {
    for (int i = 0; i < kMaxPeers; i++) {
      if (g_peers[i].state == PeerState::kBound) {
        logPeer(i, "forward result_show from Harmony");
        sendFrame(g_peers[i], frame);
      }
    }
    JsonDocument ack;
    ack["v"] = 1;
    ack["t"] = "result_ack";
    ack["m"] = id;
    JsonObject d = ack["d"].to<JsonObject>();
    d["shown"] = true;
    std::string out;
    serializeJson(ack, out);
    sendHarmonyFrame(out);
  } else if (std::strcmp(type, "ping") == 0) {
    JsonDocument pong;
    pong["v"] = 1;
    pong["t"] = "pong";
    pong["m"] = id;
    pong["d"].to<JsonObject>();
    std::string out;
    serializeJson(pong, out);
    sendHarmonyFrame(out);
  }
}

class HarmonyServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* server) override {
    g_harmonyConnected = true;
    g_harmonyFramer.reset();
    const std::vector<uint16_t> ids = server->getPeerDevices();
    if (!ids.empty()) {
      const uint16_t mtu = server->getPeerMTU(ids.front());
      if (mtu >= 23) g_harmonyMtu = mtu;
    }
    logPeer(-1, "harmony connected mtu=" + std::to_string(g_harmonyMtu));
  }
  void onDisconnect(NimBLEServer* server) override {
    (void)server;
    g_harmonyConnected = false;
    g_harmonyFramer.reset();
    logPeer(-1, "harmony disconnected");
    restartHarmonyAdvertising();
  }
  void onMTUChange(uint16_t mtu, ble_gap_conn_desc* desc) override {
    (void)desc;
    if (mtu >= 23) g_harmonyMtu = mtu;
  }
};

class HarmonyRxCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* character) override {
    const NimBLEAttValue& value = character->getValue();
    if (value.size() == 0) return;
    std::lock_guard<std::mutex> lock(g_dataMutex);
    g_harmonyPending.append(reinterpret_cast<const char*>(value.data()),
                             value.size());
  }
};

HarmonyServerCallbacks g_harmonyServerCallbacks;
HarmonyRxCallbacks g_harmonyRxCallbacks;

void setupHarmonyServer() {
  g_harmonyServer = NimBLEDevice::createServer();
  if (g_harmonyServer == nullptr) return;
  g_harmonyServer->setCallbacks(&g_harmonyServerCallbacks, false);
  g_harmonyServer->advertiseOnDisconnect(true);
  NimBLEService* service = g_harmonyServer->createService(kPassportServiceUuid);
  if (service == nullptr) return;
  NimBLECharacteristic* rx = service->createCharacteristic(
      kPassportRxUuid, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  if (rx != nullptr) rx->setCallbacks(&g_harmonyRxCallbacks);
  g_harmonyTx = service->createCharacteristic(kPassportTxUuid,
                                              NIMBLE_PROPERTY::NOTIFY);
  service->start();
  restartHarmonyAdvertising();
}

void drawHubState() {
  const char* title = g_paused ? "PAUSED" : "SCANNING";
  if (activeCount(PeerState::kConnecting) > 0) title = "CONNECTING";
  else if (connectedPeerCount() > 0) {
    title = activeCount(PeerState::kBound) > 0 ? "BOUND" : "HELLO";
  }
  M5.Display.fillScreen(TFT_BLACK);
  drawHeader(title);
  M5.Display.setTextColor(TFT_GREEN, TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(6, 34);
  M5.Display.printf("PEERS %d/%d", connectedPeerCount(), kMaxPeers);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(1);
  M5.Display.setCursor(6, 68);
  M5.Display.printf("wifi %s  phone %s",
                    WiFi.status() == WL_CONNECTED ? "ok" : "off",
                    g_harmonyConnected ? "on" : "-");
  int y = 86;
  for (int i = 0; i < kMaxPeers && y < M5.Display.height() - 14; i++) {
    const Peer& p = g_peers[i];
    if (p.state == PeerState::kFree) continue;
    M5.Display.setCursor(6, y);
    const char* st = p.state == PeerState::kBound ? "B"
                      : p.state == PeerState::kHello ? "H"
                      : p.state == PeerState::kConnecting ? "C"
                                                          : "X";
    M5.Display.printf("%d %s %s %s", i + 1, addressSuffix(p.address).c_str(),
                      p.shortId.empty() ? "-" : p.shortId.c_str(), st);
    y += 14;
  }
}

bool sendFrame(Peer& peer, const std::string& frame) {
  if (peer.client == nullptr || !peer.client->isConnected() ||
      peer.rx == nullptr) {
    return false;
  }
  std::string wire = frame;
  if (wire.empty() || wire.back() != '\n') wire.push_back('\n');
  const bool ok =
      peer.rx->writeValue(reinterpret_cast<const uint8_t*>(wire.data()),
                          wire.size(), true);
  if (!ok) logPeer(-1, "write failed");
  return ok;
}

void sendHello(int index) {
  Peer& peer = g_peers[index];
  const std::string id = nextMessageId(peer);
  const std::string frame =
      std::string("{\"v\":1,\"t\":\"hello\",\"m\":\"") + id +
      "\",\"d\":{\"proto\":[1],\"client\":\"" + kGatewayFw + "\"}}";
  logPeer(index, "tx hello " + id);
  sendFrame(peer, frame);
  peer.lastPingAtMs = millis();
}

void sendPing(int index) {
  Peer& peer = g_peers[index];
  const std::string id = nextMessageId(peer);
  const std::string frame =
      std::string("{\"v\":1,\"t\":\"ping\",\"m\":\"") + id + "\",\"d\":{}}";
  sendFrame(peer, frame);
  peer.lastPingAtMs = millis();
}

void sendResult(int index, const GatewayView& view) {
  Peer& peer = g_peers[index];
  const std::string id = nextMessageId(peer);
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
  logPeer(index, "tx result_show " + frame);
  sendFrame(peer, frame);
}

// 读取当前的后端接入地址：优先取 NVS 里保存的值（串口 `base <url>` 写入），
// 没有则用默认的已备案生产域名。末尾斜杠一律去掉，避免拼出 //v1/ 这种双斜杠。
std::string gatewayBaseUrl() {
  std::string base = g_prefs.getString(kBaseUrlPrefKey, kDefaultBaseUrl).c_str();
  if (base.empty()) base = kDefaultBaseUrl;
  while (!base.empty() && base.back() == '/') base.pop_back();
  return base;
}

bool httpGet(const std::string& url, std::string& body, int& code) {
  if (WiFi.status() != WL_CONNECTED) {
    code = -1;
    return false;
  }

  // 先把主机名解析出来。解析不了 = 设备侧 DNS/ARP 状态坏了，
  // 实测这种状态会把设备卡住半小时（后端明明是好的、PC 也能通），
  // 只有重新走 DHCP 才能解开；解析得了却连不上则是别的原因，
  // 重建租约没用，别把 WiFi 折腾坏。
  const std::string host = urlHost(url);
  bool hostIsIpLiteral = !host.empty();
  for (char c : host) {
    if (c != '.' && (c < '0' || c > '9')) {
      hostIsIpLiteral = false;
      break;
    }
  }
  if (!hostIsIpLiteral && !host.empty()) {
    IPAddress resolved;
    if (WiFi.hostByName(host.c_str(), resolved) != 0) {
      logPeer(-1, "dns resolve failed host=" + host);
      code = -1;
      g_consecutiveTransportFails++;
      if (g_consecutiveTransportFails >= kWifiRepairAfterFails) {
        g_consecutiveTransportFails = 0;
        g_wifiRepairRequested = true;
      }
      return false;
    }
  }

  HTTPClient http;
  http.setConnectTimeout(4000);
  http.setTimeout(4000);
  // https:// 必须显式给 TLS 客户端，http:// 用明文客户端。
  // 证书不校验（setInsecure）：设备端没有 CA 链路，源站证书也尚未落地，
  // 一旦校验就会让每一次请求都失败。
  const bool useTls = url.rfind("https://", 0) == 0;

  // ⚠️ 两个 client 必须在**本函数的整个生命周期内**保持存活。
  // HTTPClient::begin(client, url) 只保存 client 的指针，真正用它是在后面的
  // http.GET() 里。如果 client 是块内局部变量，出块即析构，HTTPClient 里留下的
  // 就是悬垂指针 —— 读到的 socket 状态是已释放内存里的垃圾，HTTPClient 于是可能
  // 跳过 TLS 连接、直接把**明文 HTTP**发到 443，源站 nginx 回
  // "The plain HTTP request was sent to HTTPS port"（HTTP 400）。
  // 现场实测正是这样：同一台 PC 用完全相同的请求头打同一地址返回 200，
  // 而真机返回 400。Arduino 官方例程把 client 放在全局，正是这个原因。
  WiFiClient plainClient;
  WiFiClientSecure secureClient;

  bool started = false;
  if (useTls) {
    secureClient.setInsecure();
    started = http.begin(secureClient, String(url.c_str()));
  } else {
    started = http.begin(plainClient, String(url.c_str()));
  }
  if (!started) {
    code = -2;
    return false;
  }
  code = http.GET();
  // 解析是好的，失败发生在 TCP/TLS —— 不是租约的问题，不重建 WiFi。
  g_consecutiveTransportFails = 0;
  // 失败时也要把响应体取回来：4xx/5xx 的正文往往就是唯一能定位问题的信息
  // （例如 nginx 的 400 正文会直接说明是不是"明文打到了 HTTPS 端口"）。
  if (code > 0) body = http.getString().c_str();
  http.end();
  return code == 200;
}

bool fetchViewFrom106(const std::string& shortId, GatewayView& out) {
  const std::string base = gatewayBaseUrl();
  std::string body;
  int code = 0;
  if (httpGet(base + "/v1/jobfair/passport/view?short_id=" + shortId, body,
              code)) {
    if (parseResultView(body, out)) return true;
    logPeer(-1, "view parse failed, body=" + body);
  } else {
    // 取数失败要留下原因，否则现场只能看到"降级兜底"，看不出是链路、域名还是解析坏了。
    logPeer(-1, "view fetch failed, code=" + std::to_string(code) +
                     " url=" + base + "/v1/jobfair/passport/view" +
                     " body=" + body);
    // code < 0 是**传输层**失败（DNS 解析不到 / TCP 连不上 / TLS 握手失败）。
    // fallback 走的是同一个 host，这种失败再试一次只会把阻塞时间翻倍
    // （实测 DNS 解析失败一次要把主循环卡住 7 秒），而主循环被卡住
    // 就意味着牌侧 keepalive 断档 —— 刚修好的 pong 也就白修了。
    // 只有 HTTP 层错误（4xx/5xx，主机是通的）才值得再试 fallback。
    if (code < 0) return false;
  }
  if (httpGet(base + "/v1/device-link/result?kind=jobfair.checkin&short_id=" +
                   shortId,
              body, code)) {
    if (parseResultView(body, out)) return true;
    logPeer(-1, "fallback parse failed, body=" + body);
  } else {
    logPeer(-1, "fallback fetch failed, code=" + std::to_string(code) +
                     " body=" + body);
  }
  return false;
}

bool fetchBoothsViewFrom106(const std::string& eventId, GatewayView& out,
                            size_t& inputBytes, size_t& inputCount) {
  const std::string base = gatewayBaseUrl();
  const std::string url = base + "/v1/jobfair/events/" + eventId + "/booths";
  std::string body;
  int code = 0;
  if (!httpGet(url, body, code)) {
    logPeer(-1, "booths fetch failed, code=" + std::to_string(code) +
                     " url=" + url + " body=" + body);
    return false;
  }
  size_t selected = 0;
  if (!parseBoothsView(body, out, &inputCount, &selected)) {
    logPeer(-1, "booths parse/select failed, body=" + body);
    return false;
  }
  inputBytes = body.size();
  std::string display;
  for (size_t i = 0; i < out.lines.size(); i++) {
    if (i > 0) display += " | ";
    display += out.lines[i];
  }
  logPeer(-1, "booth-select served_by=hub input_bytes=" +
                   std::to_string(inputBytes) + " input_booths=" +
                   std::to_string(inputCount) + " output_lines=" +
                   std::to_string(selected) + " cache=miss lines=" + display);
  return true;
}

GatewayView buildDegradedView(const std::string& shortId) {
  GatewayView view;
  view.kind = "jobfair.checkin";
  view.status = "degraded";
  view.headline = "PASSPORT-" + shortId;
  view.lines.push_back("M5 hub online");
  view.lines.push_back("106 view unavailable");
  view.ttlSeconds = 30;
  return view;
}

// --- 现场诊断 ---
// 换场地时最费时间的判断是「我连不上，是密码错、SSID 不存在，还是 AP 在 5GHz
// 而 ESP32-S3 物理上根本扫不到？」。ESP32-S3 的射频只有 2.4 GHz
// （乐盛数据手册：2412~2484 MHz，IEEE 802.11b/g/n），5 GHz AP 它连扫都扫不到，
// 于是表现和「SSID 不存在」完全一样：NO_AP_FOUND。
//
// 所以这两个命令的价值在于把判断从「猜」变成「看」：
//   wifi scan   —— 列出本机 2.4 GHz 能看到的 AP；找不到目标 SSID 时给出频段提示
//   wifi status —— 打印当前连接的 SSID/BSSID/信道/RSSI 与 WiFi 状态码
//   base test   —— 主动探一次后端，直接告诉操作者链路通不通
//
// wifi scan 必须异步：同步扫描会阻塞 2–4 秒，而 handleSerialConfig() 在 loop() 里
// 同步调用，阻塞会卡住 BLE 主循环，足以让 supervision timeout 掉线。
// 所以这里只发起扫描，结果在 loop() 里轮询 scanComplete() 时打印。
//
// ⚠️ Arduino-ESP32 2.0.x 的扫描 API 语义容易踩坑（WiFiScan.h / WiFiScan.cpp）：
//   scanNetworks(async=true, ...) 成功发起时返回 WIFI_SCAN_RUNNING(-1)，
//     既不是 0 也不是网络数。把 <0 当「失败」会把成功发起误判成失败。
//   scanComplete() 返回 int16_t：WIFI_SCAN_RUNNING(-1)=仍在扫描，
//     WIFI_SCAN_FAILED(-2)=失败或框架内部超时，>=0=扫描完成且该值就是网络数量。
//     这个库里**没有** scanCount() 这个 API——网络数直接取 scanComplete() 的返回值。
void startWifiScan() {
  if (g_wifiScanPending) {
    logPeer(-1, "wifi scan already running");
    return;
  }
  const int16_t rc = WiFi.scanNetworks(/*async=*/true, /*show_hidden=*/false);
  if (rc != WIFI_SCAN_RUNNING) {
    logPeer(-1, "wifi scan failed to start, rc=" + std::to_string(rc));
    return;
  }
  g_wifiScanPending = true;
  g_wifiScanStartMs = millis();
  logPeer(-1, "wifi scan started (2.4 GHz only; 5 GHz APs are invisible to ESP32-S3)");
}

// 在 loop() 中调用；扫描完成时打印结果。
void pollWifiScan() {
  if (!g_wifiScanPending) return;
  const int16_t rc = WiFi.scanComplete();
  if (rc == WIFI_SCAN_RUNNING) {
    // 仍在扫描。框架自身 6 秒（300ms × 20 信道）后会回 WIFI_SCAN_FAILED，
    // 这里再兜一层 10 秒上限，防止框架侧状态异常时永远挂着。
    if (millis() - g_wifiScanStartMs > 10000) {
      g_wifiScanPending = false;
      WiFi.scanDelete();
      logPeer(-1, "wifi scan timed out after 10s");
    }
    return;
  }
  g_wifiScanPending = false;
  if (rc < 0) {
    // WIFI_SCAN_FAILED：框架侧失败或内部超时。scanDelete() 在扫描仍在飞行时调用是安全的
    // ——它把结果指针置空，之后的完成回调会重新分配，_getScanInfoByIndex 也做了 null 检查。
    WiFi.scanDelete();
    logPeer(-1, "wifi scan failed, rc=" + std::to_string(rc));
    return;
  }
  const int found = rc;  // scanComplete() 的返回值本身就是扫到的网络数量
  logPeer(-1, "wifi scan found=" + std::to_string(found));
  if (found <= 0) {
    logPeer(-1, "no 2.4 GHz AP in range; check the router's 2.4 GHz radio");
    WiFi.scanDelete();
    return;
  }
  for (int i = 0; i < found; i++) {
    logPeer(-1, std::string("ap ") + std::to_string(i) + " ssid=" +
                     WiFi.SSID(i).c_str() + " rssi=" +
                     std::to_string(WiFi.RSSI(i)) + " ch=" +
                     std::to_string(WiFi.channel(i)) +
                     (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? " open" : " secured"));
  }
  if (!g_wifiSsid.empty()) {
    bool seen = false;
    for (int i = 0; i < found; i++) {
      if (g_wifiSsid == WiFi.SSID(i).c_str()) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      logPeer(-1, "current ssid '" + g_wifiSsid +
                       "' NOT in the 2.4 GHz scan; either the name is wrong, "
                       "or it only exists on a 5 GHz radio");
    }
  }
  WiFi.scanDelete();
}

void reportWifiStatus() {
  const wl_status_t st = WiFi.status();
  logPeer(-1, std::string("wifi status=") + std::to_string(static_cast<int>(st)) +
                   " (" + wifiStatusName(st) + ")");
  logPeer(-1, "wifi ssid=" + (g_wifiSsid.empty() ? "<unset>" : g_wifiSsid) +
                   " ip=" + WiFi.localIP().toString().c_str() +
                   " rssi=" + std::to_string(WiFi.RSSI()));
}

// 主动探一次后端，把「固件配好了吗」变成一个能看见的结果，而不是靠工牌屏显猜。
void reportBaseTest() {
  const std::string base = gatewayBaseUrl();
  logPeer(-1, "base test url=" + base);
  std::string body;
  int code = 0;
  const bool ok = httpGet(base + "/healthz", body, code);
  if (ok) {
    logPeer(-1, "base test OK code=" + std::to_string(code) + " body=" + body);
  } else {
    logPeer(-1, "base test FAILED code=" + std::to_string(code) +
                     " (negative = transport error, e.g. TLS handshake blocked)");
    // 4xx/5xx 的正文是最有价值的线索：nginx 的 400 正文会直接写明
    // "The plain HTTP request was sent to HTTPS port" 之类的原因。
    if (!body.empty()) {
      logPeer(-1, "base test body=" + body);
    }
    logPeer(-1, "if this is https and the domain is not filed yet, the source "
                "host drops the handshake; try the http:// base or `base <url>`");
  }
}

void pushViewForPeer(int index) {
  Peer& peer = g_peers[index];
  if (peer.state != PeerState::kBound || peer.shortId.empty()) return;
  if (WiFi.status() != WL_CONNECTED &&
      millis() - peer.boundAtMs < kWifiWaitMs) {
    peer.lastInfo = "waiting for wifi";
    peer.nextRefreshAtMs = millis() + 1000;
    return;
  }
  GatewayView view;
  // 退路熔断：后端刚失败过就先别再连着卡。
  // DNS 解析失败一次要把 BLE 主循环卡住 7 秒，多块牌各刷一次就是十几秒 ——
  // 牌侧 keepalive 会因此断档。退避窗口内直接走降级视图，等窗口过去再试。
  const bool inBackoff =
      g_lastFetchFailMs != 0 &&
      (millis() - g_lastFetchFailMs) < kFetchFailBackoffMs;
  if (!g_eventId.empty()) {
    const bool cacheHit = g_boothCacheValid &&
                          (millis() - g_boothCacheAtMs) < kBoothCacheTtlMs;
    if (cacheHit) {
      view = g_boothCache;
      std::string display;
      for (size_t i = 0; i < view.lines.size(); i++) {
        if (i > 0) display += " | ";
        display += view.lines[i];
      }
      logPeer(-1, "booth-select served_by=hub input_bytes=" +
                       std::to_string(g_boothCacheInputBytes) +
                       " input_booths=" + std::to_string(g_boothCacheInputCount) +
                       " output_lines=" + std::to_string(view.lines.size()) +
                       " cache=hit lines=" + display);
    } else if (inBackoff) {
      view = buildDegradedView(peer.shortId);
    } else {
      size_t inputBytes = 0;
      size_t inputCount = 0;
      if (fetchBoothsViewFrom106(g_eventId, view, inputBytes, inputCount)) {
        g_boothCache = view;
        g_boothCacheAtMs = millis();
        g_boothCacheValid = true;
        g_boothCacheInputBytes = inputBytes;
        g_boothCacheInputCount = inputCount;
        g_lastFetchFailMs = 0;
      } else {
        g_lastFetchFailMs = millis();
        view = buildDegradedView(peer.shortId);
      }
    }
  } else if (inBackoff) {
    view = buildDegradedView(peer.shortId);
  } else if (!fetchViewFrom106(peer.shortId, view)) {
    g_lastFetchFailMs = millis();
    view = buildDegradedView(peer.shortId);
  } else {
    g_lastFetchFailMs = 0;
  }
  sendResult(index, view);
  peer.resultUntilMs = millis() + view.ttlSeconds * 1000;
  peer.nextRefreshAtMs = millis() + (view.ttlSeconds + 5) * 1000;
  peer.lastInfo = view.status;
  drawHubState();
}

void pushViewToAll() {
  for (int i = 0; i < kMaxPeers; i++) {
    if (g_peers[i].state == PeerState::kBound) pushViewForPeer(i);
  }
}

void handleFrame(int index, const std::string& frame) {
  Peer& peer = g_peers[index];
  logPeer(index, "rx " + frame);
  JsonDocument doc;
  if (deserializeJson(doc, frame) != DeserializationError::Ok) {
    logPeer(index, "bad json");
    return;
  }
  const char* type = doc["t"] | "";
  if (std::strcmp(type, "hello_ack") == 0) {
    const char* shortId = doc["d"]["short_id"] | "";
    const char* fw = doc["d"]["fw"] | "";
    if (shortId[0] == '\0') {
      peer.lastInfo = "hello_ack missing short_id";
      return;
    }
    peer.shortId = shortId;
    peer.fw = fw;
    peer.boundAtMs = millis();
    peer.state = PeerState::kBound;
    peer.lastInfo = "bound";
    logPeer(index, "bound peer=" + peer.shortId + " fw=" + peer.fw +
                       " addr=" + peer.address);
    drawHubState();
    pushViewForPeer(index);
  } else if (std::strcmp(type, "result_ack") == 0) {
    const bool shown = doc["d"]["shown"] | false;
    logPeer(index, std::string("result_ack shown=") + (shown ? "1" : "0"));
  } else if (std::strcmp(type, "pong") == 0) {
    logPeer(index, "pong");
  } else if (std::strcmp(type, "ping") == 0) {
    // 牌侧 keepalive：每 DL_PING_INTERVAL_MS(10s) 主动发一次 ping，
    // **只有收到 pong 才会把 ping_missed 清零**；累到 DL_PING_MISS_LIMIT(3)
    // 之后，下一次 tick 就判 FAULT，牌随即主动 terminate 连接
    // （ble_gap_terminate，hci_reason=19），日志是 "session requested disconnect"。
    //
    // 这里漏掉这个分支的后果是**每 4 个 tick 必然断链一次**：
    // 10s(tick1,missed=1) → 20s(missed=2) → 30s(missed=3) → 40s(FAULT 断链)。
    // 实测：牌在 131747ms 连接、171856ms 主动断开，间隔 40109ms，与模型吻合。
    // 注意：这个 ping 分支此前只存在于 Harmony 通道，牌通道漏了。
    const char* replyTo = doc["m"] | "";
    JsonDocument pong;
    pong["v"] = 1;
    pong["t"] = "pong";
    pong["m"] = replyTo;
    pong["d"].to<JsonObject>();
    std::string out;
    serializeJson(pong, out);
    sendFrame(peer, out);
    logPeer(index, "pong -> " + std::string(replyTo));
  } else if (std::strcmp(type, "err") == 0) {
    const std::string code = doc["d"]["code"] | "";
    logPeer(index, "peer err: " + code);
    if (code == "BUSY" && peer.resultUntilMs > millis()) {
      peer.nextRefreshAtMs = peer.resultUntilMs + 1000;
    }
  }
}

void cleanupPeer(int index, const char* reason) {
  Peer& peer = g_peers[index];
  if (peer.state == PeerState::kFree) return;
  logPeer(index, std::string("cleanup: ") + reason + " addr=" + peer.address);
  if (peer.client != nullptr) {
    if (peer.client->isConnected()) peer.client->disconnect();
    NimBLEDevice::deleteClient(peer.client);
  }
  peer = Peer{};
  drawHubState();
}

class PeerClientCallbacks : public NimBLEClientCallbacks {
 public:
  explicit PeerClientCallbacks(int index) : index_(index) {}
  void onDisconnect(NimBLEClient* pClient) override {
    (void)pClient;
    if (g_peers[index_].state != PeerState::kFree) {
      logPeer(index_, "client disconnect addr=" + g_peers[index_].address +
                          " short=" + g_peers[index_].shortId);
      g_peers[index_].state = PeerState::kDisconnected;
      g_peers[index_].lastInfo = "disconnected";
    }
  }

 private:
  int index_;
};

std::array<PeerClientCallbacks, kMaxPeers> g_clientCallbacks = {
    PeerClientCallbacks(0), PeerClientCallbacks(1), PeerClientCallbacks(2)};

class ScanCallbacks : public NimBLEAdvertisedDeviceCallbacks {
  void onResult(NimBLEAdvertisedDevice* device) override {
    if (device == nullptr) return;
    const std::string name = device->getName();
    const std::string address = device->getAddress().toString();
    // Only connect to badges that explicitly identify as Passport-*; matching
    // only the shared service UUID could pull in unrelated peers.
    if (name.rfind("Passport-", 0) != 0) return;
    logPeer(-1, "scan candidate name=" + name + " addr=" + address);
    if (isSavedPeerAddress(address)) return;
    // 入队，不再用单槽变量覆盖。这里也**不**立刻停扫描：
    // 停掉就只会收到第一个候选，一轮扫描里其余的牌全都丢了。
    enqueueTarget(address);
  }
};

ScanCallbacks g_scanCallbacks;

bool startPeerConnection(const std::string& address) {
  const int index = findFreePeer();
  if (index < 0) return false;
  Peer& peer = g_peers[index];
  peer = Peer{};
  peer.state = PeerState::kConnecting;
  peer.address = address;
  peer.framer.setFrameCallback(
      [index](const std::string& frame) { handleFrame(index, frame); });
  peer.framer.setErrorCallback([index](const char* code) {
    logPeer(index, std::string("codec error: ") + (code == nullptr ? "" : code));
  });
  drawHubState();
  logPeer(index, "connecting " + address);
  peer.client = NimBLEDevice::createClient();
  if (peer.client == nullptr) {
    peer = Peer{};
    return false;
  }
  peer.client->setClientCallbacks(&g_clientCallbacks[index], false);
  peer.client->setConnectTimeout(6);
  if (!peer.client->connect(NimBLEAddress(address))) {
    logPeer(index, "connect failed");
    NimBLEDevice::deleteClient(peer.client);
    peer = Peer{};
    drawHubState();
    return false;
  }
  logPeer(index, "connected mtu=" + std::to_string(peer.client->getMTU()));
  NimBLERemoteService* service =
      peer.client->getService(NimBLEUUID(kPassportServiceUuid));
  if (service == nullptr) {
    logPeer(index, "service missing");
    cleanupPeer(index, "service missing");
    return false;
  }
  peer.rx = service->getCharacteristic(NimBLEUUID(kPassportRxUuid));
  peer.tx = service->getCharacteristic(NimBLEUUID(kPassportTxUuid));
  if (peer.rx == nullptr || peer.tx == nullptr) {
    cleanupPeer(index, "characteristic missing");
    return false;
  }
  if (!peer.tx->subscribe(true, [index](NimBLERemoteCharacteristic* chr,
                                       uint8_t* data, size_t len, bool notify) {
        (void)chr;
        (void)notify;
        if (data == nullptr || len == 0) return;
        std::lock_guard<std::mutex> lock(g_dataMutex);
        g_peers[index].rxPending.insert(g_peers[index].rxPending.end(), data,
                                        data + len);
      })) {
    cleanupPeer(index, "subscribe failed");
    return false;
  }
  logPeer(index, "subscribed tx");
  peer.state = PeerState::kHello;
  peer.stateAtMs = millis();
  sendHello(index);
  drawHubState();
  return true;
}

void setupWifi() {
  g_wifiSsid = g_prefs.getString("wifi_ssid", "").c_str();
  g_wifiPass = g_prefs.getString("wifi_pass", "").c_str();
  if (g_wifiSsid.empty()) g_wifiSsid = GATEWAY_WIFI_SSID;
  if (g_wifiPass.empty()) g_wifiPass = GATEWAY_WIFI_PASS;
  if (g_wifiSsid.empty()) {
    logPeer(-1, "wifi credentials missing; starting provisioning portal");
    startProvisioningPortal();
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.begin(g_wifiSsid.c_str(), g_wifiPass.c_str());
  logPeer(-1, "wifi connecting ssid=" + g_wifiSsid);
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
      const std::string sub = line.substr(5);
      if (sub == "scan") {
        startWifiScan();
      } else if (sub == "status") {
        reportWifiStatus();
      } else {
        const size_t split = sub.find(' ');
        if (split != std::string::npos) {
          const std::string ssid = sub.substr(0, split);
          const std::string pass = sub.substr(split + 1);
          g_prefs.putString("wifi_ssid", ssid.c_str());
          g_prefs.putString("wifi_pass", pass.c_str());
          g_wifiSsid = ssid;
          g_wifiPass = pass;
          WiFi.disconnect();
          WiFi.begin(g_wifiSsid.c_str(), g_wifiPass.c_str());
          logPeer(-1, "wifi saved; reconnecting");
        } else {
          logPeer(-1, "wifi usage: wifi <ssid> <pass> | wifi scan | wifi status");
        }
      }
    } else if (line == "event") {
      logPeer(-1, "event = " + (g_eventId.empty() ? "<unset>" : g_eventId));
    } else if (line.rfind("event ", 0) == 0) {
      std::string id = line.substr(6);
      while (!id.empty() && id.front() == ' ') id.erase(id.begin());
      bool valid = !id.empty() && id.size() <= 64;
      for (char c : id) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-')) {
          valid = false;
          break;
        }
      }
      if (!valid) {
        logPeer(-1, "event usage: event <event_id> (alnum and '-', <=64)");
      } else {
        g_eventId = id;
        g_prefs.putString(kEventIdPrefKey, g_eventId.c_str());
        g_boothCacheValid = false;
        logPeer(-1, "event saved = " + g_eventId);
      }
    } else if (line == "base") {
      logPeer(-1, "base = " + gatewayBaseUrl());
    } else if (line.rfind("base ", 0) == 0) {
      const std::string url = line.substr(5);
      if (url.empty()) {
        logPeer(-1, "base = " + gatewayBaseUrl());
      } else if (url == "test") {
        reportBaseTest();
      } else if (url.rfind("http://", 0) != 0 &&
                 url.rfind("https://", 0) != 0) {
        logPeer(-1, "base must start with http:// or https://");
      } else {
        g_prefs.putString(kBaseUrlPrefKey, url.c_str());
        logPeer(-1, "base saved = " + gatewayBaseUrl());
      }
    } else if (line == "wifi-reset") {
      g_prefs.remove("wifi_ssid");
      g_prefs.remove("wifi_pass");
      logPeer(-1, "wifi credentials cleared; rebooting to provisioning");
      Serial.flush();
      delay(200);
      ESP.restart();
    } else if (line == "status") {
      for (int i = 0; i < kMaxPeers; i++) {
        const Peer& p = g_peers[i];
        if (p.state == PeerState::kFree) continue;
        logPeer(i, std::string("peer ") + p.address + " state=" +
                       std::to_string(static_cast<int>(p.state)) +
                       " short=" + p.shortId + " info=" + p.lastInfo);
      }
      logPeer(-1, "peers=" + std::to_string(connectedPeerCount()) + "/" +
                       std::to_string(kMaxPeers));
      // wifi 打可读状态名，别再打裸数字：wl_status_t 里 1 是 WL_NO_SSID_AVAIL，
      // 很容易被误读成「已连接」。
      logPeer(-1, std::string("wifi=") + wifiStatusName(WiFi.status()) +
                       " pending=" + std::to_string(pendingTargetCount()) +
                       " heap=" + std::to_string(ESP.getFreeHeap()));
      logPeer(-1, "base = " + gatewayBaseUrl());
      logPeer(-1, "event = " + (g_eventId.empty() ? "<unset>" : g_eventId));
    } else if (line == "targets") {
      // 现场诊断用：新上电的牌如果一直没被认领，先看它有没有进候选队列。
      const std::vector<std::string> items = pendingTargetsSnapshot();
      logPeer(-1, "pending=" + std::to_string(items.size()));
      for (size_t i = 0; i < items.size(); i++) {
        logPeer(-1, "  q" + std::to_string(i) + " " + items[i]);
      }
    } else if (line == "refresh") {
      g_boothCacheValid = false;
      pushViewToAll();
    } else if (line == "pause") {
      g_paused = true;
      for (int i = 0; i < kMaxPeers; i++) cleanupPeer(i, "paused");
      drawHubState();
      logPeer(-1, "paused");
    } else if (line == "resume") {
      g_paused = false;
      g_nextScanAtMs = millis();
      drawHubState();
      logPeer(-1, "resumed");
    }
    line.clear();
  }
}

void tickPeers() {
  // 本轮要刷新的 peer（最多一块）。取数是阻塞的，DNS 失败一次要 7 秒；
  // 多块牌在同一轮里各取一次，主循环就被卡住十几秒，牌侧 keepalive 断档。
  // 所以先把所有 peer 的 ping 发完，再只给一块牌取数。
  int refreshIndex = -1;
  for (int i = 0; i < kMaxPeers; i++) {
    Peer& peer = g_peers[i];
    if (peer.state == PeerState::kFree) continue;

    if (peer.state == PeerState::kDisconnected) {
      cleanupPeer(i, "disconnected");
      g_nextScanAtMs = millis() + 200;
      continue;
    }

    if (peer.state == PeerState::kHello &&
        millis() - peer.stateAtMs >= kHelloTimeoutMs) {
      logPeer(i, "hello timeout");
      cleanupPeer(i, "hello timeout");
      g_nextScanAtMs = millis() + 200;
      continue;
    }

    if (peer.client == nullptr || !peer.client->isConnected()) {
      cleanupPeer(i, "client not connected");
      g_nextScanAtMs = millis() + 200;
      continue;
    }

    {
      std::vector<uint8_t> batch;
      {
        std::lock_guard<std::mutex> lock(g_dataMutex);
        if (!peer.rxPending.empty()) batch.swap(peer.rxPending);
      }
      if (!batch.empty()) {
        peer.framer.push(batch.data(), batch.size(), millis());
      }
    }
    peer.framer.poll(millis());

    if (peer.state == PeerState::kBound) {
      if (millis() - peer.lastPingAtMs >= kPingIntervalMs) {
        sendPing(i);
      }
      if (refreshIndex < 0 && peer.nextRefreshAtMs != 0 &&
          millis() >= peer.nextRefreshAtMs) {
        refreshIndex = i;
      }
    }
  }
  if (refreshIndex >= 0) {
    g_peers[refreshIndex].nextRefreshAtMs = 0;
    pushViewForPeer(refreshIndex);
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  logPeer(-1, "setup start");
  g_prefs.begin("passport", false);
  g_eventId = g_prefs.getString(kEventIdPrefKey, "").c_str();

  auto cfg = M5.config();
  cfg.clear_display = true;
  M5.begin(cfg);
  logPeer(-1, "M5 display ready");
  M5.Display.setBrightness(128);
  M5.Display.fillScreen(TFT_BLACK);

  setupWifi();
  if (g_provisioningActive) {
    logPeer(-1, "hub entering wifi provisioning mode");
    return;
  }

  NimBLEDevice::init("Passport-HUB1");
  NimBLEDevice::setMTU(247);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);
  g_harmonyFramer.setFrameCallback(
      [](const std::string& frame) { handleHarmonyFrame(frame); });
  g_harmonyFramer.setErrorCallback([](const char* code) {
    logPeer(-1, std::string("harmony codec error: ") +
                     (code == nullptr ? "" : code));
  });
  setupHarmonyServer();
  g_scan = NimBLEDevice::getScan();
  g_scan->setAdvertisedDeviceCallbacks(&g_scanCallbacks, false);
  g_scan->setActiveScan(true);
  g_scan->setInterval(45);
  g_scan->setWindow(30);

  drawHubState();
  logPeer(-1, std::string("hub ready max_peers=") + std::to_string(kMaxPeers));
}

void loop() {
  M5.update();
  if (g_provisioningActive) {
    loopProvisioning();
    delay(10);
    return;
  }
  handleSerialConfig();
  pollWifiScan();

  // WiFi 自愈：连续多次 DNS 解析失败说明租约/ARP 状态坏了，
  // 重新走一次 DHCP。这件事之前只能靠人工重启才能解开。
  if (g_wifiRepairRequested) {
    g_wifiRepairRequested = false;
    logPeer(-1, "wifi repair: reconnect after repeated dns failures");
    WiFi.reconnect();
  }

  const bool wifiNow = WiFi.status() == WL_CONNECTED;
  if (wifiNow != g_wifiWasConnected) {
    g_wifiWasConnected = wifiNow;
    if (wifiNow) {
      logPeer(-1, "wifi connected ip=" +
                       std::string(WiFi.localIP().toString().c_str()));
      pushViewToAll();
    } else {
      logPeer(-1, "wifi lost");
    }
    drawHubState();
  }

  tickPeers();

  {
    std::string harmonyBatch;
    {
      std::lock_guard<std::mutex> lock(g_dataMutex);
      if (!g_harmonyPending.empty()) harmonyBatch.swap(g_harmonyPending);
    }
    if (!harmonyBatch.empty()) {
      g_harmonyFramer.push(reinterpret_cast<const uint8_t*>(harmonyBatch.data()),
                           harmonyBatch.size(), millis());
    }
    g_harmonyFramer.poll(millis());
  }

  // 扫描 / 认领调度。
  // 旧实现只有一个「最后命中」的单槽变量，而且在轮询结果之前就把槽清空：
  // 后到的候选会覆盖先到的候选，最后只剩一条 —— 而那条通常还是已经连着的牌，
  // 新上电的牌于是永远排不上队。现在改成：扫描回调只负责入队，
  // loop 每次取一个候选去连。
  if (!g_paused && findFreePeer() >= 0) {
    std::string address;
    while (takeTarget(address)) {
      if (isSavedPeerAddress(address)) continue;  // 已经连上了，丢掉即可
      // 建链前先停扫描，避免扫描与连接同时占用射频资源。
      if (g_scan != nullptr && g_scan->isScanning()) g_scan->stop();
      logPeer(-1, "claim target addr=" + address);
      startPeerConnection(address);
      break;  // 一次只连一个：连接过程是阻塞的
    }
    if (g_scan != nullptr && !g_scan->isScanning() &&
        millis() >= g_nextScanAtMs) {
      g_nextScanAtMs = millis() + kBleScanRestartGapMs;
      logPeer(-1, "ble scan start window=1s cycle=5s");
      g_scan->start(kBleScanDurationSecs, false);
    }
  }

  if (millis() - g_lastDisplayAtMs >= 5000) {
    g_lastDisplayAtMs = millis();
    logPeer(-1, std::string("status peers=") +
                     std::to_string(connectedPeerCount()) +
                     " wifi=" + wifiStatusName(WiFi.status()) +
                     " heap=" + std::to_string(ESP.getFreeHeap()));
    drawHubState();
  }
  delay(10);
}
