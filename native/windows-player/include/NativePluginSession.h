#pragma once
#include "Action75Wallpaper.h"
#include "FrameHandoff.h"
#include "DeviceRemoval.h"
#include "WallpaperTrust.h"
#include <filesystem>
#include <memory>
#include <functional>
#include <d3d12.h>
#include <string>
#include <optional>

namespace action75 {
// Native-only trusted policy, resolved by the player's policy store before
// launch. Empty digest is confined-only for legacy internal/test callers.
struct ExecutableLaunchPolicy {
  ExecutableRoute route = ExecutableRoute::ExternalSandbox;
  std::string digest, revision;
  bool reuseBuiltin = true; // Performance choice only; never grants authority.
};
class Dx12Output;
class NativePluginSession {
public:
  // Validate returns the texture without copying it. Present (synchronous)
  // and Interactive only copy it. The player alone submits the current frame.
  // Poll a pending Interactive frame on the next paced tick or Discard it.
  enum class CompositionFrame : uint32_t { Present, Validate, Interactive, Discard };
  NativePluginSession();
  ~NativePluginSession();
  NativePluginSession(const NativePluginSession &) = delete;
  NativePluginSession &operator=(const NativePluginSession &) = delete;
  bool start(ID3D11Device *, const std::filesystem::path &packRoot,
             const std::filesystem::path &module, unsigned width, unsigned height,
             const std::string &settingsJson, std::string &error, HANDLE cancel = nullptr, const ExecutableLaunchPolicy &policy = {});
  // Compiled data route: no module path or executable consent is accepted here.
  bool startData(ID3D11Device *, const std::filesystem::path &dataRoot,
                 unsigned width, unsigned height, const std::string &description,
                 std::string &error, HANDLE cancel = nullptr);
  bool start12(ID3D12Device *, const std::filesystem::path &packRoot,
               const std::filesystem::path &module, unsigned width, unsigned height,
               const std::string &settingsJson, std::string &error,
               DWORD initializeTimeout = 5000, HANDLE cancel = nullptr, DWORD initGraceMs = 0, const ExecutableLaunchPolicy &policy = {});
  bool startComposition(LUID adapter, HANDLE surface, const std::filesystem::path &packRoot,
                        const std::filesystem::path &module, unsigned width, unsigned height,
                        const std::string &settingsJson, std::string &error,
                        bool premultipliedAlpha = false, DWORD initializeTimeout = 5000,
                        HANDLE cancel = nullptr, DWORD initGraceMs = 0, const ExecutableLaunchPolicy &policy = {},
                        ID3D12Device **cancelledDevice = nullptr, ID3D12CommandQueue *previousQueue = nullptr);
  bool renderComposition(double seconds, int32_t &nextDelay, CompositionFrame frame,
                         HRESULT &present, std::string &error, HANDLE cancel = nullptr);
  DeviceRemoval deviceRemoval() const noexcept;
  bool compositionDeviceLost() const noexcept { return bool(deviceRemoval()); }
  std::shared_ptr<Dx12Output> compositionOutput() const noexcept;
  bool renderPending() const noexcept;
  bool eventPending() const noexcept;
  bool hitTestPending() const noexcept;
  bool mailboxPending() const noexcept;
  // Borrow on the player thread for one wait only. On a successful wait,
  // consume the auto-reset signal before dispatching messages or replacing
  // this scene. Poll the same operation to validate status and fence values.
  // nullptr means the normal bounded polling schedule is still required.
  HANDLE pendingWakeHandle() noexcept;
  void consumePendingWake(HANDLE signaled) noexcept;
  void requestPreview(bool enabled, bool due);
  const struct PreviewPixels *previewFrame(bool &delayed) const;
  bool renderTimedOut() const noexcept { return renderTimedOut_; }
  // Observe workerDone on the CPU and signal (or enqueue a signal of)
  // workerDone + 1 after the host finishes reading. Interactive copy may
  // return Pending without queueing any commands or returning ownership.
  // Continue polling the same frame (or discard) before another callback.
  using Copy12 = std::function<FrameHandoff(ID3D12Resource *,ID3D12Fence *,UINT64,std::string &)>;
  bool render12(double seconds,int32_t &nextDelay,const Copy12 &copy,std::string &error,
                HANDLE cancel = nullptr, bool interactive = false);
  // Consume a final diagnostic reply from an already exited worker. No
  // output handoff is needed because that process cannot submit another frame.
  bool pollExitedRender(std::string &error);
  bool stagingBusy() const noexcept { return stagingBusy_; }
  bool initializationTimedOutInPlugin() const noexcept { return initializationTimedOutInPlugin_; }
  // Only explicit composition-surface or presentation failure merits shared-output retry.
  // An explicit device-unsupported reply instead permits a different adapter.
  // Unknown, containment, source, cancellation and timeout failures stop.
  enum class OutputRetry { None, Shared, AlternateAdapter };
  OutputRetry outputRetry() const noexcept { return outputRetry_; }
  bool compositionDeviceUnsupported() const noexcept { return outputRetry_ == OutputRetry::AlternateAdapter; }
  bool canRetryWithOtherOutput() const noexcept { return outputRetry_ != OutputRetry::None; }
  bool canRetryWithSharedOutput() const noexcept { return outputRetry_ == OutputRetry::Shared; }
  // Interactive input may return before the callback completes. A completed
  // Event owns its settings patch until the caller applies it; synchronous
  // settings/validation calls retain their original completion contract.
  bool event(const A75Event &, std::string &error, bool interactive = false);
  bool pollEvent(uint32_t &type, std::string &error);
  std::string takeSettingsPatch();
  // A window hit test cannot wait for a plugin indefinitely. Interactive
  // queries return false for a hit when the reply is not ready; that late
  // result must be drained and discarded, never reused at another point.
  bool hitTest(float x, float y, bool &hit, std::string &error, bool interactive = false);
  bool pollHitTest(std::string &error);
  // Like a shared DX12 frame, an interactive DX11 frame owns both its
  // callback and the texture handoff. Poll or discard the same frame until
  // renderPending() clears; a discarded frame does not require a target.
  enum class SharedFrame11 { Synchronous, Interactive, Discard };
  bool render(ID3D11Texture2D *target, double monotonicSeconds, int32_t &nextDelayMs, std::string &error,
              SharedFrame11 mode = SharedFrame11::Synchronous);
  bool active() const noexcept;
  unsigned renderAbi() const noexcept;
  DWORD workerPid() const noexcept;
  bool builtinDeviceReused() const noexcept;
  // Explicit diagnostic sample for the controlled A/B test. No periodic
  // polling or resource query is added to ordinary input/render/idle work.
  struct BuiltinMemorySample { uint64_t localBytes, nonLocalBytes, budget; };
  bool requestBuiltinMemorySample() noexcept;
  std::optional<BuiltinMemorySample> builtinMemorySample() const noexcept;
  const char *executionMode() const noexcept;
  struct DataMetrics { unsigned effects=0, particles=0, evicted=0, atlas=0; bool backgroundCopy=false; };
  // Present only for an active compiled-data worker. Read once per status.
  std::optional<DataMetrics> dataMetrics() const noexcept;
  std::string diagnosticSummary() const;
  HANDLE exitHandle() const noexcept;
  void stop() noexcept;

private:
  struct Impl;
  bool failWorker(std::string &error, const char *message);
  template<class Launch> bool startCandidate(std::string &error, bool compositionRoute, Launch launch);
  std::unique_ptr<Impl> impl_;
  DeviceRemoval stoppedRemoval_;
  bool renderTimedOut_ = false;
  bool stagingBusy_ = false;
  bool initializationTimedOutInPlugin_ = false;
  // An unattempted worker may still need fallback if surface creation fails.
  OutputRetry outputRetry_ = OutputRetry::Shared;
};
} // namespace action75
