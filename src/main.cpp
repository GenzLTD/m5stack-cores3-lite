#include <Arduino.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <esp_mac.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "link/LinkFramer.h"
#include "link/LinkSession.h"
#include "link/PassportBle.h"

namespace {

constexpr const char* kFirmwareVersion = "m5sticks3/0.1.0";
constexpr int kKeyCount = 2;

passport::LinkFramer g_framer;
passport::PassportBle g_ble;
std::unique_ptr<passport::LinkSession> g_session;
Preferences g_prefs;

// BLE 写回调运行在 nimble_host 任务且栈很小：只把原始字节搬进缓冲，
// 真正的分帧/JSON/notify 全部挪到 loop() 主任务，避免 host 任务栈溢出重启。
std::mutex g_rxMutex;
std::vector<uint8_t> g_rxPending;

int displayWidth() { return M5.Display.width(); }
int displayHeight() { return M5.Display.height(); }

std::string defaultShortId() {
  uint8_t mac[6] = {0};
  if (esp_read_mac(mac, ESP_MAC_BT) != ESP_OK) {
    return "P0001";
  }
  char buffer[5] = {0};
  snprintf(buffer, sizeof(buffer), "%02X%02X", mac[4], mac[5]);
  return std::string(buffer);
}

std::string uppercase(const std::string& text) {
  std::string out = text;
  for (size_t i = 0; i < out.size(); i++) {
    if (out[i] >= 'a' && out[i] <= 'z') {
      out[i] = static_cast<char>(out[i] - 'a' + 'A');
    }
  }
  return out;
}

const char* stateLabel(passport::LinkState state) {
  switch (state) {
    case passport::LinkState::Connected:
      return "CONNECTED";
    case passport::LinkState::Bound:
      return "READY";
    case passport::LinkState::Showing:
      return "SHOWING";
    case passport::LinkState::Fault:
      return "FAULT";
    case passport::LinkState::Idle:
    default:
      return "IDLE";
  }
}

void drawHeader(const char* label) {
  M5.Display.fillRect(0, 0, displayWidth(), 22, TFT_DARKGREEN);
  M5.Display.setTextSize(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_DARKGREEN);
  M5.Display.setCursor(4, 7);
  M5.Display.printf("PASSPORT  %s", label);
}

void drawScreen(const char* label, const char* title, const char* line1,
                const char* line2, const char* footer) {
  M5.Display.fillScreen(TFT_BLACK);
  drawHeader(label);
  M5.Display.setTextColor(TFT_GREEN, TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(6, 40);
  M5.Display.printf("%s", title);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(1);
  M5.Display.setCursor(6, 80);
  M5.Display.printf("%s", line1);
  M5.Display.setCursor(6, 96);
  M5.Display.printf("%s", line2);
  if (footer != nullptr) {
    M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    M5.Display.setCursor(6, displayHeight() - 32);
    M5.Display.printf("%s", footer);
  }
}

void drawIdle() {
  const std::string shortId = g_session ? g_session->shortId() : "";
  M5.Display.fillScreen(TFT_BLACK);
  drawHeader(stateLabel(passport::LinkState::Idle));
  M5.Display.setTextColor(TFT_GREEN, TFT_BLACK);
  M5.Display.setTextSize(3);
  M5.Display.setCursor(6, 44);
  M5.Display.printf("%s", shortId.c_str());
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(1);
  M5.Display.setCursor(6, 88);
  M5.Display.printf("%s", "Passport-");
  M5.Display.setCursor(6, 102);
  M5.Display.printf("waiting for phone");
  M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  M5.Display.setCursor(6, displayHeight() - 30);
  M5.Display.printf("%s", "Bluetooth advertising");
}

void drawConnected() {
  drawScreen("CONNECTED", "LINK", "phone connected", "waiting for hello",
             nullptr);
}

void drawBound() {
  const std::string shortId = g_session ? g_session->shortId() : "";
  M5.Display.fillScreen(TFT_BLACK);
  drawHeader(stateLabel(passport::LinkState::Bound));
  M5.Display.setTextColor(TFT_GREEN, TFT_BLACK);
  M5.Display.setTextSize(3);
  M5.Display.setCursor(6, 44);
  M5.Display.printf("%s", shortId.c_str());
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(1);
  M5.Display.setCursor(6, 92);
  M5.Display.printf("%s", "bound, ready");
  M5.Display.setCursor(6, 108);
  M5.Display.printf("%s", "push result from ImartOS");
}

void drawFault() {
  drawScreen("FAULT", "FAULT", "protocol error", "reconnecting", nullptr);
}

void drawResult(const passport::ResultShow& result) {
  M5.Display.fillScreen(TFT_BLACK);
  drawHeader(stateLabel(passport::LinkState::Showing));
  M5.Display.setTextColor(result.status == "ok" ? TFT_GREEN : TFT_ORANGE,
                          TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(6, 34);
  M5.Display.setTextWrap(true);
  M5.Display.printf("%s", result.headline.c_str());
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(1);
  int y = 82;
  for (const std::string& line : result.lines) {
    M5.Display.setCursor(6, y);
    M5.Display.printf("%s", line.c_str());
    y += 18;
  }
  M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  M5.Display.setCursor(6, displayHeight() - 26);
  M5.Display.printf("%s", result.kind.c_str());
}

void onStateChanged(passport::LinkState state) {
  switch (state) {
    case passport::LinkState::Connected:
      drawConnected();
      break;
    case passport::LinkState::Bound:
      drawBound();
      break;
    case passport::LinkState::Showing:
      break;
    case passport::LinkState::Fault:
      drawFault();
      break;
    case passport::LinkState::Idle:
    default:
      drawIdle();
      break;
  }
}

bool onResult(const passport::ResultShow& result) {
  drawResult(result);
  return true;
}

}  // namespace

void setup() {
  Serial.begin(115200);
  g_prefs.begin("passport", false);

  auto cfg = M5.config();
  cfg.clear_display = true;
  M5.begin(cfg);
  M5.Display.setBrightness(128);

  std::string shortId = g_prefs.getString("short_id", "").c_str();
  if (shortId.size() < 4) {
    shortId = defaultShortId();
  }
  const std::string entryUrl = g_prefs.getString("entry_url", "").c_str();

  passport::ScreenSpec screen;
  screen.width = M5.Display.width();
  screen.height = M5.Display.height();

  g_session.reset(new passport::LinkSession(
      kFirmwareVersion, shortId, entryUrl, screen, kKeyCount, psramFound()));

  g_session->setSendCallback([](const std::string& frame) { g_ble.send(frame); });
  g_session->setStateCallback(onStateChanged);
  g_session->setResultCallback(onResult);
  g_session->setDisconnectCallback([]() { g_ble.disconnect(); });

  g_framer.setFrameCallback([](const std::string& frame) {
    g_session->handleFrame(frame, millis());
  });
  g_framer.setErrorCallback([](const char* code) {
    g_session->handleCodecError(code, millis());
  });

  g_ble.setRxCallback([](const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) {
      return;
    }
    std::lock_guard<std::mutex> lock(g_rxMutex);
    g_rxPending.insert(g_rxPending.end(), data, data + len);
  });
  g_ble.setConnectCallback([](uint16_t mtu) {
    g_session->setMtu(mtu);
    g_session->onConnected(millis());
  });
  g_ble.setDisconnectCallback([]() {
    g_framer.reset();
    g_session->onDisconnected();
  });

  const std::string suffix =
      uppercase(shortId.size() > 4 ? shortId.substr(shortId.size() - 4)
                                   : shortId);
  const std::string deviceName = "Passport-" + suffix;

  drawIdle();
  if (!g_ble.begin(deviceName)) {
    M5.Display.fillScreen(TFT_BLACK);
    M5.Display.setTextColor(TFT_RED, TFT_BLACK);
    M5.Display.setTextSize(2);
    M5.Display.setCursor(6, 40);
    M5.Display.printf("%s", "BLE init failed");
    Serial.println("BLE init failed");
    return;
  }

  Serial.printf("device=%s short_id=%s\n", deviceName.c_str(),
                shortId.c_str());
}

void loop() {
  M5.update();
  {
    std::vector<uint8_t> batch;
    {
      std::lock_guard<std::mutex> lock(g_rxMutex);
      if (!g_rxPending.empty()) {
        batch.swap(g_rxPending);
      }
    }
    if (!batch.empty()) {
      g_framer.push(batch.data(), batch.size(), millis());
    }
  }
  g_framer.poll(millis());
  if (g_session) {
    g_session->tick(millis());
  }
  static uint32_t lastLog = 0;
  if (millis() - lastLog >= 3000) {
    lastLog = millis();
    Serial.printf("state=%s ble=%d adv=%d mtu=%u heap=%u\n",
                  g_session ? stateLabel(g_session->state()) : "none",
                  g_ble.connected() ? 1 : 0, g_ble.advertising() ? 1 : 0, g_ble.mtu(),
                  static_cast<unsigned>(ESP.getFreeHeap()));
  }
  delay(5);
}
