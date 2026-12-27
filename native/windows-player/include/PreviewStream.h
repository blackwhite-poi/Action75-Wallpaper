#pragma once

#include "Dx12Output.h"
#include "PlayerConfig.h"
#include "PreviewPipeWriter.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace action75 {
// Only instantiated for the manager's isolated, offscreen player. The real
// player never reads back a surface or receives these synthetic gestures.
class PreviewStream {
public:
  static constexpr unsigned Width = 768, Height = 288, Fps = 30;

  explicit PreviewStream(HANDLE pipe) : writer_(pipe, WireBytes) {}
  void requestStop() noexcept { writer_.requestStop(); }
  bool connected() const noexcept { return writer_.connected(); }
  bool fenceCommand(std::string_view action, std::chrono::milliseconds budget) {
    return writer_.fenceCommand(action, budget);
  }
  void resumeSource(bool changed) { writer_.resumeSource(changed); }
  void discardPending() { writer_.discardPending(); }

  template<class Output> bool send(Output &output, std::string &error) {
    const std::array<std::uint32_t, 2> size = {output.width(), output.height()};
    if (size[0] != Width || size[1] != Height)
      return false;
    if (!connected()) return false;
    return output.readFrame([&](UINT pitch, BYTE *pixels) {
      constexpr DWORD stride = Width * 4;
      if (pitch < stride) return false;
      // GPU mapping remains on its owning render thread. Copy into the fixed
      // owned queue before returning/unmapping. A blocked reader can retain
      // only its in-flight frame and the latest one, never unbounded history.
      return writer_.submit([&](std::uint8_t* wire) {
        encodePreviewWire(wire,pixels,size[0],size[1],pitch);
      });
    }, error);
  }

  static KeyMapping key(const PlayerConfig &mapping, const nlohmann::json &request) {
    if (request.contains("code")) {
      const auto code = request.at("code").get<std::string>();
      if (const auto *known = mapping.findCode(code))
        return *known;
      if (code == "Fn")
        if (auto fn = mapping.fnKey())
          return *fn;
      throw std::runtime_error("Unknown preview key");
    }
    const auto x = request.at("x").get<float>(), y = request.at("y").get<float>();
    if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1) || mapping.keys().empty())
      throw std::runtime_error("Invalid preview location");
    // Position-based scenes receive the exact click. Key-specific scenes
    // need a real key code too, measured in screen space after calibration.
    const auto distance = [&](const KeyMapping &k) {
      const float dx = (x - k.x) * Width, dy = (y - k.y) * Height;
      return dx * dx + dy * dy;
    };
    auto nearest = *std::min_element(mapping.keys().begin(), mapping.keys().end(),
        [&](const KeyMapping &a, const KeyMapping &b) { return distance(a) < distance(b); });
    nearest.x = x;
    nearest.y = y;
    return nearest;
  }

  // Selection validates the default profile. Stream only once the manager
  // supplies the current values, so the default frame cannot flash on screen.
  bool ready = false;

private:
  static constexpr DWORD WireBytes = 8 + Width * Height * 4;
  PreviewPipeWriter writer_;
};
} // namespace action75
