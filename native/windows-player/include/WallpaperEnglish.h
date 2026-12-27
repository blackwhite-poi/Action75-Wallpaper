#pragma once
#include <nlohmann/json.hpp>
#include <string>

// Package translations take precedence over the legacy title dictionary.
inline std::string englishWallpaperTitle(const std::string &id, const std::string &name,
                                         const std::string &nameEn = {}) {
  if (!nameEn.empty()) return nameEn;
  if (id == "ferrofluid-sculpt" && name == "磁流体") return "Ferrofluid Sculpture";
  static const auto titles = nlohmann::json::parse(
#include "WallpaperTitles.inc"
  );
  const auto entry = titles.find(name);
  return entry == titles.end() ? name : entry->get<std::string>();
}
