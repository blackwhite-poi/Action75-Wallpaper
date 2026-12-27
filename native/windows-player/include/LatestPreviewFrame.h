#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>
#include <chrono>
#include <algorithm>
#include <cstring>

namespace action75 {

// Preserve the original little-endian dimensions and premultiplied RGBA8
// bytes (including alpha). Caller supplies an exactly sized output slot and
// validates pitch >= width*4 before invoking. No padding crosses the wire.
inline void encodePreviewWire(std::uint8_t* dst, const std::uint8_t* pixels,
                              std::uint32_t width, std::uint32_t height, std::size_t pitch) {
  for (unsigned i=0;i<4;++i) {
    dst[i]=static_cast<std::uint8_t>(width>>(i*8));
    dst[4+i]=static_cast<std::uint8_t>(height>>(i*8));
  }
  dst+=8;
  const std::size_t stride=std::size_t(width)*4;
  if (pitch==stride) std::memcpy(dst,pixels,stride*height);
  else for(std::uint32_t y=0;y<height;++y)
    std::memcpy(dst+y*stride,pixels+y*pitch,stride);
}

// Exactly two fixed-size pixel buffers: latest pending and one immutable
// writer-owned frame. Only pointer swaps and one bounded copy take the lock;
// the only producer callback is a bounded memory copy, never IO or GPU work.
class LatestPreviewFrame {
public:
  enum class Next { Frame, Probe, Stop };
  explicit LatestPreviewFrame(std::size_t bytes) : pending_(bytes) {}
  LatestPreviewFrame(const LatestPreviewFrame&) = delete;
  LatestPreviewFrame& operator=(const LatestPreviewFrame&) = delete;

  template<class Fill> bool submit(Fill fill) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) return false;
    fill(pending_.data());
    // Only the empty-to-ready edge can wake the single writer. During a
    // drain the IPC waiter needs sent()/stop(), not pending replacements.
    const bool wake = !pendingReady_ && !suspended_ && !writing_;
    pendingReady_ = true;
    if (wake) changed_.notify_one();
    return true;
  }

  // Caller preallocates the writer slot at the same fixed size.
  Next next(std::vector<std::uint8_t>& writer, std::chrono::milliseconds probe) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!changed_.wait_for(lock, probe, [&] {
      return stopped_ || (pendingReady_ && !suspended_);
    })) return Next::Probe;
    if (stopped_) return Next::Stop;
    writer.swap(pending_);
    pendingReady_ = false;
    writing_ = true;
    return Next::Frame;
  }

  void sent() {
    std::lock_guard<std::mutex> lock(mutex_);
    writing_ = false;
    if (suspended_) changed_.notify_all();
  }

  // The legacy byte-stream has no generation tag. Fence delivery, then
  // let any in-flight frame drain before a new source can be acknowledged.
  // This wait belongs on the IPC worker, never the render thread. During
  // the wait the producer may replace the bounded pending old frame.
  bool suspendFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopped_ || suspended_) return false;
    suspended_ = true;
    if (!changed_.wait_for(lock, timeout, [&]{ return stopped_ || !writing_; }) || stopped_) {
      suspended_ = false;
      changed_.notify_all();
      return false;
    }
    return true;
  }

  void resume(bool changedSource) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!suspended_) return;
    if (changedSource) pendingReady_ = false;
    suspended_ = false;
    if (pendingReady_) changed_.notify_one();
  }

  void discardPending() {
    std::lock_guard<std::mutex> lock(mutex_);
    pendingReady_ = false;
  }

  void stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    pendingReady_ = false;
    changed_.notify_all();
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<std::uint8_t> pending_;
  bool pendingReady_ = false, writing_ = false, suspended_ = false, stopped_ = false;
};

} // namespace action75
