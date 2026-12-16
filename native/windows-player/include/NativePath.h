#pragma once
#include <filesystem>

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
} // namespace action75
