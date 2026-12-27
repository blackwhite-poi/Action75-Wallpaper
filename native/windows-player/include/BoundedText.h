#pragma once
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace action75 {
// On Windows a publisher can be blocked while the old wrapper is open.
// Finish this bounded read and release the file before parsing any JSON.
inline std::string readBoundedText(const std::filesystem::path &file, std::size_t limit,
                                   const char *sizeError, const char *readError = nullptr) {
  std::ifstream input(file, std::ios::binary | std::ios::ate);
  if (!input)
    throw std::runtime_error(readError ? readError : "Cannot read " + file.u8string());
  const auto bytes = input.tellg();
  if (bytes < 0 || bytes > static_cast<std::streamoff>(limit))
    throw std::runtime_error(sizeError);
  input.seekg(0);
  std::string text(static_cast<std::size_t>(bytes), '\0');
  if (!input.read(text.data(), static_cast<std::streamsize>(bytes)) ||
      input.peek() != std::char_traits<char>::eof() || input.bad())
    throw std::runtime_error("File changed while reading");
  return text;
}
} // namespace action75
