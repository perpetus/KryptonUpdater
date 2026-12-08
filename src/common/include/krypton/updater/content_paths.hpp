#pragma once

#include <string_view>

namespace kr::updater {

[[nodiscard]] constexpr char ContentAsciiLower(char ch) noexcept {
  return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] bool IsContentPathSafe(std::string_view path);
[[nodiscard]] bool IsContentPrerequisite(std::string_view path);

} // namespace kr::updater
