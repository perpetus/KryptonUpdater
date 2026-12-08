#pragma once

#include <string_view>

namespace kr::updater::windows {

inline constexpr char kNativePackageArchive[] = "krypton.7z";
inline constexpr char kBridgePackageArchive[] = "helium.7z";

// A signed native package has exactly one browser archive.
[[nodiscard]] constexpr std::string_view
SelectNativePackageArchive(bool has_native_archive,
                           bool has_bridge_archive) noexcept {
  if (has_native_archive == has_bridge_archive)
    return {};
  return has_native_archive ? kNativePackageArchive : kBridgePackageArchive;
}

} // namespace kr::updater::windows
