#pragma once

#include <Arduino.h>
#include <functional>
#include <string>

namespace passport {

constexpr size_t kMaxFrameBytes = 1024;
constexpr uint8_t kFrameTerminator = 0x0A;
constexpr uint32_t kPartialFrameTimeoutMs = 2000;

class LinkFramer {
 public:
  using FrameCallback = std::function<void(const std::string&)>;
  using ErrorCallback = std::function<void(const char*)>;

  void setFrameCallback(FrameCallback cb) { onFrame_ = std::move(cb); }
  void setErrorCallback(ErrorCallback cb) { onError_ = std::move(cb); }

  void push(const uint8_t* data, size_t len, uint32_t nowMs);
  void poll(uint32_t nowMs);
  void reset();

  size_t pendingBytes() const { return buffer_.size(); }

 private:
  std::string buffer_;
  uint32_t lastByteAtMs_ = 0;
  FrameCallback onFrame_;
  ErrorCallback onError_;
};

}
