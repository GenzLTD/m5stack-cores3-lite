#include "LinkFramer.h"

namespace passport {

void LinkFramer::push(const uint8_t* data, size_t len, uint32_t nowMs) {
  if (data == nullptr || len == 0) {
    return;
  }
  lastByteAtMs_ = nowMs;
  for (size_t i = 0; i < len; i++) {
    const uint8_t b = data[i];
    if (b == kFrameTerminator) {
      if (!buffer_.empty()) {
        std::string frame;
        frame.swap(buffer_);
        if (onFrame_) {
          onFrame_(frame);
        }
      }
      continue;
    }
    buffer_.push_back(static_cast<char>(b));
    if (buffer_.size() >= kMaxFrameBytes) {
      buffer_.clear();
      if (onError_) {
        onError_("FRAME_TOO_LARGE");
      }
      break;
    }
  }
}

void LinkFramer::poll(uint32_t nowMs) {
  if (buffer_.empty()) {
    return;
  }
  if (static_cast<uint32_t>(nowMs - lastByteAtMs_) >= kPartialFrameTimeoutMs) {
    buffer_.clear();
  }
}

void LinkFramer::reset() {
  buffer_.clear();
  lastByteAtMs_ = 0;
}

}  // namespace passport
