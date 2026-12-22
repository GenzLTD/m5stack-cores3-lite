#include "PassportBle.h"

#include <vector>

namespace passport {
namespace {

constexpr uint16_t kPreferredMtu = 247;

}  // namespace

bool PassportBle::begin(const std::string& deviceName) {
  NimBLEDevice::init(deviceName);
  NimBLEDevice::setMTU(kPreferredMtu);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);

  server_ = NimBLEDevice::createServer();
  if (server_ == nullptr) {
    return false;
  }
  server_->setCallbacks(this);

  NimBLEService* service = server_->createService(kServiceUuid);
  if (service == nullptr) {
    return false;
  }

  NimBLECharacteristic* rx =
      service->createCharacteristic(kRxCharUuid,
                                    NIMBLE_PROPERTY::WRITE |
                                        NIMBLE_PROPERTY::WRITE_NR);
  if (rx == nullptr) {
    return false;
  }
  rx->setCallbacks(this);

  tx_ = service->createCharacteristic(kTxCharUuid, NIMBLE_PROPERTY::NOTIFY);
  if (tx_ == nullptr) {
    return false;
  }

  service->start();
  restartAdvertising();
  return true;
}

void PassportBle::send(const std::string& text) {
  if (!connected_ || tx_ == nullptr || text.empty()) {
    return;
  }
  const uint16_t chunkSize = mtu_ > 3 ? static_cast<uint16_t>(mtu_ - 3) : 20;
  size_t offset = 0;
  while (offset < text.size()) {
    size_t remaining = text.size() - offset;
    size_t length = remaining < chunkSize ? remaining : chunkSize;
    tx_->setValue(reinterpret_cast<const uint8_t*>(text.data() + offset),
                  static_cast<size_t>(length));
    tx_->notify();
    offset += length;
  }
}

void PassportBle::restartAdvertising() {
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  if (advertising == nullptr) {
    return;
  }
  advertising->addServiceUUID(kServiceUuid);
  advertising->setScanResponse(true);
  advertising->start();
}

bool PassportBle::advertising() {
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  return advertising != nullptr && advertising->isAdvertising();
}

void PassportBle::disconnect() {
  if (server_ == nullptr) {
    return;
  }
  const std::vector<uint16_t> ids = server_->getPeerDevices();
  if (!ids.empty()) {
    server_->disconnect(ids.front());
  }
}

void PassportBle::updateMtu() {
  if (server_ == nullptr || !connected_) {
    return;
  }
  const std::vector<uint16_t> ids = server_->getPeerDevices();
  if (ids.empty()) {
    return;
  }
  const uint16_t negotiated = server_->getPeerMTU(ids.front());
  if (negotiated > 0) {
    mtu_ = negotiated;
  }
}

void PassportBle::onConnect(NimBLEServer* server) {
  connected_ = true;
  mtu_ = 23;
  updateMtu();
  if (onConnect_) {
    onConnect_(mtu_);
  }
}

void PassportBle::onDisconnect(NimBLEServer* server) {
  connected_ = false;
  mtu_ = 23;
  if (onDisconnect_) {
    onDisconnect_();
  }
  restartAdvertising();
}

void PassportBle::onMTUChange(uint16_t mtu, ble_gap_conn_desc* desc) {
  mtu_ = mtu;
}

void PassportBle::onWrite(NimBLECharacteristic* characteristic) {
  if (!onRx_) {
    return;
  }
  const NimBLEAttValue& value = characteristic->getValue();
  if (value.size() == 0) {
    return;
  }
  onRx_(value.data(), value.size());
}

}  // namespace passport
