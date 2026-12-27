#pragma once
#include <algorithm>
#include <cstddef>
#include <string_view>

namespace action75 {
// Shared grammar; callers retain their own length and reserved-name rules.
inline bool validAsciiIdentifier(std::string_view text, std::size_t maximum) {
  return !text.empty() && text.size()<=maximum &&
      std::all_of(text.begin(),text.end(),[](unsigned char c) {
        return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-';
      });
}
} // namespace action75
