#pragma once

#include "krypton/updater/release_manifest.hpp"

#include <optional>

namespace kr::updater::windows {

inline constexpr std::size_t kChannelHeadLimit = 2048;

struct ChannelHead {
  std::uint64_t sequence{};
  std::uint64_t issued{};
  std::uint64_t expires{};
  BrowserVersion version{};
  std::string version_text;
  std::string release_sha256;
};

// Omitting the clock permits reading a previously authenticated floor.
[[nodiscard]] std::expected<ChannelHead, std::string>
ParseChannelHead(std::string_view bytes, std::optional<std::uint64_t> now);

[[nodiscard]] bool MatchesChannelHead(const ChannelHead &head,
                                      const SignedRelease &release,
                                      std::string_view original_json);

} // namespace kr::updater::windows
