#pragma once

#include "krypton/updater/content_release.hpp"
#include "krypton/updater/prepared_update_payload.hpp"
#include "krypton/updater/release_manifest.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace kr::updater::windows {

using ContentDownload = std::function<std::expected<void, std::string>(
    const SignedAsset &, const std::filesystem::path &)>;
using ContentLog = std::function<void(std::string_view)>;

[[nodiscard]] std::expected<ContentRelease, std::string>
ParseVerifiedContentRelease(std::string_view metadata, std::uint64_t now,
                            bool allow_expired = false);

[[nodiscard]] std::expected<void, std::string>
StageSignedContent(std::string_view metadata,
                   std::string_view installed_version,
                   const std::filesystem::path &application,
                   const std::filesystem::path &cache, bool require_delta,
                   std::uint64_t now, const ContentDownload &download,
                   const ContentLog &log, bool full_only = false);

[[nodiscard]] std::expected<PreparedUpdatePayload, std::string>
EnsurePreparedContent(const SignedRelease &release,
                      std::string_view installed_version,
                      const std::filesystem::path &application,
                      const std::filesystem::path &cache,
                      const std::filesystem::path &pending, bool require_delta,
                      std::uint64_t now, const ContentDownload &download,
                      const ContentLog &log);

[[nodiscard]] std::expected<SignedRelease, std::string>
ParseAnySignedRelease(std::string_view metadata, std::uint64_t now,
                      bool allow_expired = false);

// The background worker holds its exclusive lock during cleanup.
void ClearCompletedContentUpdate(const std::filesystem::path &cache) noexcept;
void ClearOfflineContentUpdate(const std::filesystem::path &cache) noexcept;
void ClearObsoleteContentUpdate(const std::filesystem::path &cache,
                                const SignedRelease &release) noexcept;

} // namespace kr::updater::windows
