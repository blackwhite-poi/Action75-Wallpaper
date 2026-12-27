#pragma once

#include <windows.h>
#include <array>
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <cstdint>
#include <string>
#include <string_view>

namespace action75::worker {
// This identity is compared only after a Builtin proof has been created from the
// immutable reviewed pack bytes. It is not, by itself, authority to launch code.
struct BuiltinReuseIdentity {
  LUID adapter{};
  std::string module;
  std::string moduleDigest;
};
inline bool validDigest(std::string_view text) noexcept {
  return text.size() == 64 && std::all_of(text.begin(), text.end(), [](const char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}
inline bool sameBuiltinReuseIdentity(const BuiltinReuseIdentity &a,
                                    const BuiltinReuseIdentity &b) noexcept {
  return a.adapter.HighPart == b.adapter.HighPart && a.adapter.LowPart == b.adapter.LowPart &&
         !a.module.empty() && a.module == b.module && validDigest(a.moduleDigest) &&
         a.moduleDigest == b.moduleDigest;
}

// Side-by-side scene construction was reviewed only for the four Atlas variants.
// Callers must separately obtain an exact reviewed Builtin proof; this allowlist
// merely narrows reuse and never changes execution authority.
inline bool isReviewedAtlasVariant(std::string_view id) noexcept {
  return id == "afterimage" || id == "carrier" || id == "folio" || id == "tidal-glass";
}

// Separate from the existing per-scene callback mailbox. Only a verified builtin
// worker receives this inherited mapping and events; there is no named object or
// public command endpoint. The host duplicates per-scene handles into that PID.
// The recipient validates the entire candidate again before accepting a channel.
inline constexpr uint32_t ReuseControlVersion = 1;
inline constexpr unsigned MaxBuiltinScenes = 2; // current + speculative candidate
inline constexpr size_t ReusePathChars = 32768;
enum class ReuseOp : uint32_t { Attach = 1, Shutdown = 2 };
struct ReuseChannels {
  uintptr_t mapping = 0, request = 0, response = 0, target = 0, fence = 0, done = 0;
};
struct ReuseControl {
  uint32_t version = ReuseControlVersion;
  ReuseOp op = ReuseOp::Attach;
  uint64_t sequence = 0;
  HRESULT status = E_PENDING;
  ReuseChannels channels{};
  LUID adapter{};
  char packDigest[65]{};
  wchar_t pack[ReusePathChars]{};
  wchar_t module[ReusePathChars]{};
};
inline bool validAttachControl(const ReuseControl &r) noexcept {
  if (r.version != ReuseControlVersion || r.op != ReuseOp::Attach || !r.sequence ||
      r.packDigest[64] != '\0' || !validDigest(std::string_view(r.packDigest, 64)) ||
      !r.pack[0] || !std::wmemchr(r.pack, L'\0', ReusePathChars) ||
      !r.module[0] || !std::wmemchr(r.module, L'\0', ReusePathChars)) return false;
  // The shared fence is optional for composition. All actual handles are
  // nonzero, distinct, and never INVALID_HANDLE_VALUE (including pseudo-handle).
  std::array<uintptr_t, 6> handles{r.channels.mapping, r.channels.request, r.channels.response,
                                   r.channels.target, r.channels.fence, r.channels.done};
  for (size_t i = 0; i < handles.size(); ++i) {
    const auto a = handles[i];
    if (!a && i == 4) continue;
    if (!a || a >= UINTPTR_MAX - 15) return false;
    for (size_t j = 0; j < i; ++j) if (a == handles[j]) return false;
  }
  return true;
}
} // namespace action75::worker
