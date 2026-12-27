#pragma once
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#endif

namespace action75 {
// MSVC canonical() may remove the verbatim prefix from a short parent while
// keeping it on a longer child. Normalize both before comparing containment.
inline std::filesystem::path nativeAbsolutePath(const std::filesystem::path &path) {
  auto item = std::filesystem::absolute(path).lexically_normal();
#ifdef _WIN32
  const auto name = item.make_preferred().wstring();
  if (name.rfind(LR"(\\?\)", 0) != 0 && name.rfind(LR"(\\.\)", 0) != 0)
    item = name.rfind(LR"(\\)", 0) == 0 ? LR"(\\?\UNC\)" + name.substr(2) : LR"(\\?\)" + name;
#endif
  return item;
}

// Expand DOS 8.3 names for comparison with the path reported by an open
// handle. Do not use canonical() on the selected path: resolving a junction
// there would make it look identical to its destination.
inline std::filesystem::path comparisonPath(const std::filesystem::path &path) {
  auto full = nativeAbsolutePath(path);
#ifdef _WIN32
  if (full.native().find(L'~') != std::wstring::npos) {
    const DWORD size = GetLongPathNameW(full.c_str(), nullptr, 0);
    if (size) {
      std::wstring name(size, L'\0');
      const DWORD used = GetLongPathNameW(full.c_str(), name.data(), size);
      if (used && used < size) {
        name.resize(used);
        return std::filesystem::path(std::move(name));
      }
    }
  }
#endif
  return full;
}
} // namespace action75
