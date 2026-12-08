#pragma once

#include <expected>
#include <filesystem>
#include <string>

namespace kr::updater {
struct ContentDelta;
struct ContentRelease;
} // namespace kr::updater

namespace kr::updater::windows {

// The caller supplies an empty, privately owned workspace on the cache volume.
[[nodiscard]] std::expected<void, std::string> ReconstructContentPayload(
    const ContentRelease &release, const ContentDelta &delta,
    const std::filesystem::path &application,
    const std::filesystem::path &patch, const std::filesystem::path &workspace);

} // namespace kr::updater::windows
