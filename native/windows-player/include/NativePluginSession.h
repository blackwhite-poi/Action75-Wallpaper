#pragma once
#include "Action75Wallpaper.h"
#include <filesystem>
#include <memory>
#include <functional>
#include <d3d12.h>
#include <string>

namespace action75 {
class NativePluginSession {
public:
  // Interactive may yield while the worker owns the mailbox. Poll with the
  // same mode on the next paced tick before issuing any other callback.
  enum class CompositionFrame : uint32_t { Present, Validate, Prepare, Interactive };
  NativePluginSession();
  ~NativePluginSession();
  NativePluginSession(const NativePluginSession &) = delete;
  NativePluginSession &operator=(const NativePluginSession &) = delete;
  bool start(ID3D11Device *, const std::filesystem::path &packRoot,
             const std::filesystem::path &module, unsigned width, unsigned height,
             const std::string &settingsJson, std::string &error, HANDLE cancel = nullptr);
  bool start12(ID3D12Device *, const std::filesystem::path &packRoot,
               const std::filesystem::path &module, unsigned width, unsigned height,
               const std::string &settingsJson, std::string &error,
               DWORD initializeTimeout = 5000, HANDLE cancel = nullptr, DWORD initGraceMs = 0);
  bool startComposition(LUID adapter, HANDLE surface, const std::filesystem::path &packRoot,
                        const std::filesystem::path &module, unsigned width, unsigned height,
                        const std::string &settingsJson, std::string &error,
                        bool premultipliedAlpha = false, DWORD initializeTimeout = 5000,
                        HANDLE cancel = nullptr, DWORD initGraceMs = 0);
  bool renderComposition(double seconds, int32_t &nextDelay, CompositionFrame frame,
                         HRESULT &present, std::string &error, HANDLE cancel = nullptr);
  bool compositionDeviceLost() const noexcept;
  bool renderPending() const noexcept;
  void requestPreview(bool enabled, bool due);
  const struct PreviewPixels *previewFrame() const;
  bool renderTimedOut() const noexcept { return renderTimedOut_; }
  // Before returning success, observe workerDone on the CPU and signal (or
  // enqueue a signal of) workerDone + 1 after the host finishes reading.
  using Copy12 = std::function<bool(ID3D12Resource *,ID3D12Fence *,UINT64,std::string &)>;
  bool render12(double seconds,int32_t &nextDelay,const Copy12 &copy,std::string &error,
                HANDLE cancel = nullptr);
  bool stagingBusy() const noexcept { return stagingBusy_; }
  bool initializationTimedOutInPlugin() const noexcept { return initializationTimedOutInPlugin_; }
  bool compositionDeviceUnsupported() const noexcept { return compositionDeviceUnsupported_; }
  bool event(const A75Event &, std::string &error);
  std::string takeSettingsPatch();
  bool hitTest(float x, float y, bool &hit, std::string &error);
  bool render(ID3D11Texture2D *target, double monotonicSeconds, int32_t &nextDelayMs, std::string &error);
  bool active() const noexcept;
  unsigned renderAbi() const noexcept;
  DWORD workerPid() const noexcept;
  std::string diagnosticSummary() const;
  HANDLE exitHandle() const noexcept;
  void stop() noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  bool stoppedWithCompositionDeviceLoss_ = false;
  bool renderTimedOut_ = false;
  bool stagingBusy_ = false;
  bool initializationTimedOutInPlugin_ = false;
  bool compositionDeviceUnsupported_ = false;
};
} // namespace action75
