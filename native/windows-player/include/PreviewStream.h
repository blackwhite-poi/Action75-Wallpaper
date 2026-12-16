#pragma once

#include "Dx12Output.h"
#include "PlayerConfig.h"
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

  explicit PreviewStream(HANDLE pipe) : pipe_(pipe) {
    if (GetFileType(pipe_) != FILE_TYPE_PIPE)
      throw std::runtime_error("Preview requires a pipe on stdout");
  }

  // A static scene has no render deadline. A null write checks for a closed
  // reader without adding a byte to the stream or redrawing the wallpaper.
  bool connected() const noexcept {
    DWORD sent = 0;
    return WriteFile(pipe_, "", 0, &sent, nullptr) != FALSE;
  }

  template<class Output> bool send(Output &output, std::string &error) const {
    const std::array<std::uint32_t, 2> size = {output.width(), output.height()};
    if (size[0] != Width || size[1] != Height)
      return false;
    return output.readFrame([&](UINT pitch, BYTE *pixels) {
      // Little-endian width and height followed by the actual RGBA8 target.
      // Preserve premultiplied alpha exactly as supplied to the compositor.
      if (!write(size.data(), sizeof(size)))
        return false;
      constexpr DWORD stride = Width * 4;
      if (pitch == stride)
        return write(pixels, stride * Height);
      for (unsigned row = 0; row < Height; ++row)
        if (!write(pixels + row * pitch, stride))
          return false;
      return true;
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
    if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1) || mapping.keys.empty())
      throw std::runtime_error("Invalid preview location");
    // Position-based scenes receive the exact click. Key-specific scenes
    // need a real key code too, measured in screen space after calibration.
    const auto distance = [&](const KeyMapping &k) {
      const float dx = (x - k.x) * Width, dy = (y - k.y) * Height;
      return dx * dx + dy * dy;
    };
    auto nearest = *std::min_element(mapping.keys.begin(), mapping.keys.end(),
        [&](const KeyMapping &a, const KeyMapping &b) { return distance(a) < distance(b); });
    nearest.x = x;
    nearest.y = y;
    return nearest;
  }

  // Selection validates the default profile. Stream only once the manager
  // supplies the current values, so the default frame cannot flash on screen.
  bool ready = false;

private:
  HANDLE pipe_;
  bool write(const void *data, DWORD size) const noexcept {
    auto *bytes = static_cast<const BYTE *>(data);
    while (size) {
      DWORD sent = 0;
      if (!WriteFile(pipe_, bytes, size, &sent, nullptr) || !sent)
        return false;
      size -= sent;
      bytes += sent;
    }
    return true;
  }
};
} // namespace action75
