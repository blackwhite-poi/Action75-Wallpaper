#pragma once
#include "WallpaperCatalog.h"
#include "NativeRenderer.h"
#include "Action75Wallpaper.h"
#include <memory>

namespace action75 {
// The input Player owns selection, profile durability and target identity.
// This request carries only a normalized data scene and complete current values.
struct BuiltInDataRequest {
  std::filesystem::path root;
  std::string payload;
};
BuiltInDataRequest makeBuiltInDataRequest(const Pack&, const nlohmann::json& values,
                                           bool preferVolumeAtlas, bool allowBackdropCopy, bool deterministic);
struct BuiltInDataMetrics {
  std::uint32_t effects=0, particles=0, evicted=0, atlas=0;
  bool backgroundCopy=false;
};
class BuiltInDataScene {
public:
  BuiltInDataScene();
  ~BuiltInDataScene();
  BuiltInDataScene(const BuiltInDataScene&)=delete;
  bool load(const std::filesystem::path& stagedRoot, const std::string& payload,
            ID3D11Device*, ID3D11DeviceContext*, unsigned width, unsigned height, std::string& error);
  bool event(const A75Event&, std::string& error);
  // ABI-compatible delay: -1 sleeps until the next accepted event.
  bool render(const A75Frame&, int32_t& delay, std::string& error);
  BuiltInDataMetrics metrics() const noexcept;
private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace action75
