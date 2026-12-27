#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <windows.h>

namespace action75 {

// A tiny opaque GDI backing surface, only redrawn when mapped input or the
// display dimensions change. It owns no GPU device, plugin, or pack content.
class BasicKeyFeedback {
public:
  BasicKeyFeedback() = default;
  BasicKeyFeedback(const BasicKeyFeedback &) = delete;
  BasicKeyFeedback &operator=(const BasicKeyFeedback &) = delete;
  ~BasicKeyFeedback() { release(); }

  bool key(const std::string &code, float x, float y, bool down) {
    if (code.empty() || code.size() > 64 || !(x >= 0 && x <= 1 && y >= 0 && y <= 1))
      return false;
    if (down) {
      const auto found = held_.find(code);
      const std::array<float, 2> point{x, y};
      if (found != held_.end() && found->second == point)
        return true;
      if (held_.size() >= 256 && found == held_.end())
        return false;
      held_[code] = point;
      dirty_ = true;
    } else if (held_.erase(code)) {
      dirty_ = true;
    }
    return true;
  }

  void clear() noexcept {
    if (!held_.empty()) {
      held_.clear();
      dirty_ = true;
    }
  }

  // true means the backing surface is current; changed is set only for an
  // actual new GDI draw, not for a sample or an idle repaint.
  bool update(unsigned width, unsigned height, bool &changed) noexcept {
    changed = false;
    if (!width || !height || width > 4096 || height > 4096 ||
        std::uint64_t(width) * height > 4096u * 2160u) {
      release();
      return false;
    }
    if (!dc_ || width_ != width || height_ != height) {
      releaseSurface();
      dc_ = CreateCompatibleDC(nullptr);
      if (!dc_)
        return false;
      BITMAPINFO info{};
      info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      info.bmiHeader.biWidth = static_cast<LONG>(width);
      info.bmiHeader.biHeight = -static_cast<LONG>(height);
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      info.bmiHeader.biCompression = BI_RGB;
      void *pixels = nullptr;
      bitmap_ = CreateDIBSection(dc_, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
      if (!bitmap_ || !pixels) {
        releaseSurface();
        return false;
      }
      original_ = SelectObject(dc_, bitmap_);
      if (!original_ || original_ == HGDI_ERROR) {
        original_ = nullptr;
        releaseSurface();
        return false;
      }
      width_ = width;
      height_ = height;
      dirty_ = true;
    }
    if (!dirty_)
      return true;
    const HBRUSH background = CreateSolidBrush(RGB(12, 16, 24));
    const HBRUSH lit = CreateSolidBrush(RGB(112, 224, 255));
    if (!background || !lit) {
      if (background) DeleteObject(background);
      if (lit) DeleteObject(lit);
      releaseSurface();
      return false;
    }
    const RECT screen{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
    bool ok = FillRect(dc_, &screen, background) != 0;
    const LONG radius = (std::max)(2L, (std::min)(24L, static_cast<LONG>(height_ / 50)));
    for (const auto &[code, point] : held_) {
      const LONG x = coordinate(point[0], width_), y = coordinate(point[1], height_);
      const RECT marker{(std::max)(0L, x - radius), (std::max)(0L, y - radius),
                        (std::min)(screen.right, x + radius + 1),
                        (std::min)(screen.bottom, y + radius + 1)};
      ok = FillRect(dc_, &marker, lit) != 0 && ok;
    }
    DeleteObject(background);
    DeleteObject(lit);
    if (!ok || !GdiFlush()) {
      releaseSurface();
      return false;
    }
    dirty_ = false;
    changed = true;
    ++frames_;
    return true;
  }

  void release() noexcept {
    clear();
    releaseSurface();
  }
  bool ready() const noexcept { return dc_ && bitmap_ && !dirty_; }
  std::uint64_t frames() const noexcept { return frames_; }
  std::size_t count() const noexcept { return held_.size(); }
  bool paint(HDC destination, const RECT &client) const noexcept {
    return ready() && client.right - client.left == static_cast<LONG>(width_) &&
           client.bottom - client.top == static_cast<LONG>(height_) &&
           BitBlt(destination, client.left, client.top, static_cast<int>(width_),
                  static_cast<int>(height_), dc_, 0, 0, SRCCOPY) != 0;
  }
  COLORREF pixel(float x, float y) const noexcept {
    if (!ready() || !(x >= 0 && x <= 1 && y >= 0 && y <= 1))
      return CLR_INVALID;
    return GetPixel(dc_, coordinate(x, width_), coordinate(y, height_));
  }

private:
  static LONG coordinate(float normalized, unsigned size) noexcept {
    return (std::min)(static_cast<LONG>(size - 1), static_cast<LONG>(normalized * size));
  }
  void releaseSurface() noexcept {
    if (dc_ && original_) SelectObject(dc_, original_);
    if (bitmap_) DeleteObject(bitmap_);
    if (dc_) DeleteDC(dc_);
    dc_ = nullptr;
    bitmap_ = nullptr;
    original_ = nullptr;
    width_ = height_ = 0;
    dirty_ = true;
  }

  HDC dc_ = nullptr;
  HBITMAP bitmap_ = nullptr;
  HGDIOBJ original_ = nullptr;
  unsigned width_ = 0, height_ = 0;
  bool dirty_ = true;
  std::uint64_t frames_ = 0;
  std::map<std::string, std::array<float, 2>> held_;
};

} // namespace action75
