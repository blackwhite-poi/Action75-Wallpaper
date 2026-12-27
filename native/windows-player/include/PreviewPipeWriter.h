#pragma once

#include "LatestPreviewFrame.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <thread>
#include <stdexcept>
#include <string_view>

namespace action75 {

// Writer owns no D3D resources or borrowed GPU pointers. All blocking pipe IO
// stays here. The inherited stdout handle remains owned by the process.
class PreviewPipeWriter {
public:
  PreviewPipeWriter(HANDLE pipe, DWORD frameBytes)
      : pipe_(pipe), bytes_(frameBytes), latest_(frameBytes) {
    if (GetFileType(pipe_) != FILE_TYPE_PIPE)
      throw std::runtime_error("Preview requires a pipe on stdout");
    writer_ = std::thread([this] { deliver(); });
  }
  PreviewPipeWriter(const PreviewPipeWriter&) = delete;
  PreviewPipeWriter& operator=(const PreviewPipeWriter&) = delete;
  ~PreviewPipeWriter() {
    requestStop();
    // Anonymous inherited stdout is synchronous. Cancel the writer's
    // specific pending operation. Retrying covers the narrow entry race.
    if (writer_.joinable()) {
      while (WaitForSingleObject(writer_.native_handle(), 10) == WAIT_TIMEOUT)
        CancelSynchronousIo(writer_.native_handle());
      writer_.join();
    }
  }
  void requestStop() noexcept {
    stopping_.store(true);
    alive_.store(false);
    latest_.stop(); // Wake any IPC source drain before the server is joined.
  }
  bool connected() const noexcept { return alive_.load(); }
  bool suspendSource(std::chrono::milliseconds timeout) { return latest_.suspendFor(timeout); }
  // The original stdout protocol cannot retract a partial frame. Only the
  // private IPC thread may wait. On failure the caller must not dispatch the
  // transition or acknowledge success. A subsequent attempt may drain it.
  static bool needsFence(std::string_view action) {
    return action == "selectPack" || action == "pause" || action == "hide";
  }
  bool fenceCommand(std::string_view action, std::chrono::milliseconds budget = std::chrono::seconds(3)) {
    const auto timeout = std::chrono::milliseconds(action == "selectPack" ? 3000 : 150);
    return !needsFence(action) || suspendSource((std::min)(budget, timeout));
  }
  void resumeSource(bool changed) { latest_.resume(changed); }
  void discardPending() { latest_.discardPending(); }
  template<class Fill> bool submit(Fill fill) {
    return connected() && latest_.submit(fill);
  }

private:
  HANDLE pipe_;
  DWORD bytes_;
  LatestPreviewFrame latest_;
  std::atomic<bool> alive_{true}, stopping_{false};
  std::thread writer_;

  void deliver() noexcept {
    try {
      std::vector<std::uint8_t> wire(bytes_);
      while (!stopping_.load()) {
        const auto task = latest_.next(wire, std::chrono::milliseconds(500));
        if (task == LatestPreviewFrame::Next::Stop || stopping_.load()) break;
        if (task == LatestPreviewFrame::Next::Probe) {
          DWORD sent=0;
          if (!WriteFile(pipe_,"",0,&sent,nullptr)) break;
          continue;
        }
        // A failed write must wake a source drain as *stopped*, never as a
        // successful frame completion (even for a single scheduler tick).
        if (!write(wire.data(), static_cast<DWORD>(wire.size()))) break;
        latest_.sent();
      }
    } catch (...) { /* A failed writer closes only the private preview. */ }
    alive_.store(false);
    latest_.stop();
  }

  bool write(const void *data, DWORD size) const noexcept {
    auto *bytes = static_cast<const BYTE *>(data);
    while (size && !stopping_.load()) {
      DWORD sent = 0;
      if (!WriteFile(pipe_, bytes, size, &sent, nullptr) || !sent)
        return false;
      size -= sent;
      bytes += sent;
    }
    return size == 0;
  }
};

} // namespace action75
