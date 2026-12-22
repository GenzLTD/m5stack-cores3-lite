#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>

#include <functional>
#include <string>

namespace passport {

constexpr const char* kServiceUuid = "f037f70b-31a1-4734-864f-bf17913f39bc";
constexpr const char* kRxCharUuid = "0c289b39-d3e3-46e2-99e0-a8f1f5a0d555";
constexpr const char* kTxCharUuid = "02536e6f-96a2-4efb-91ae-d133d27a084e";

class PassportBle : private NimBLEServerCallbacks,
                    private NimBLECharacteristicCallbacks {
 public:
  using RxCallback = std::function<void(const uint8_t*, size_t)>;
  using ConnectCallback = std::function<void(uint16_t)>;
  using DisconnectCallback = std::function<void()>;

  void setRxCallback(RxCallback cb) { onRx_ = std::move(cb); }
  void setConnectCallback(ConnectCallback cb) { onConnect_ = std::move(cb); }
  void setDisconnectCallback(DisconnectCallback cb) {
    onDisconnect_ = std::move(cb);
  }

  bool begin(const std::string& deviceName);
  void send(const std::string& text);
  void restartAdvertising();
  void disconnect();
  void updateMtu();

  bool connected() const { return connected_; }
  uint16_t mtu() const { return mtu_; }
  bool advertising();

 private:
  void onConnect(NimBLEServer* server) override;
  void onDisconnect(NimBLEServer* server) override;
  void onMTUChange(uint16_t mtu, ble_gap_conn_desc* desc) override;
  void onWrite(NimBLECharacteristic* characteristic) override;

  NimBLEServer* server_ = nullptr;
  NimBLECharacteristic* tx_ = nullptr;
  bool connected_ = false;
  uint16_t mtu_ = 23;

  RxCallback onRx_;
  ConnectCallback onConnect_;
  DisconnectCallback onDisconnect_;
};

}  // namespace passport
