#pragma once

#include "krypton/updater/windows/channel_head.hpp"
#include "krypton/updater/windows/http_downloader.hpp"

#include <functional>

namespace kr::updater::windows {

struct DiscoveredHead {
  ChannelHead head;
  std::string envelope;
  std::string etag;
  bool primary{};
};

struct ReleaseDetails {
  SignedRelease release;
  std::string json;
  std::string signature;
};

using AcceptDiscoveredHead = std::function<bool(const DiscoveredHead &)>;

[[nodiscard]] std::expected<DiscoveredHead, std::string>
DiscoverChannelHead(HttpDownloader &http, std::uint64_t now, bool no_cache,
                    std::stop_token stop = {}, std::string_view cached = {},
                    std::string_view etag = {},
                    const AcceptDiscoveredHead &accept = {});

[[nodiscard]] std::expected<ReleaseDetails, std::string>
FetchReleaseDetails(HttpDownloader &http, std::uint64_t now,
                    const ChannelHead *head, std::stop_token stop = {});

// Retain incomplete bytes in the per-install cache under the signed hash.
[[nodiscard]] std::expected<void, std::string> DownloadUpdateAsset(
    HttpDownloader &http, const SignedRelease &release,
    const SignedAsset &asset, const std::filesystem::path &packages,
    const std::filesystem::path &destination,
    const DownloadProgressCallback &progress = {}, std::stop_token stop = {});

} // namespace kr::updater::windows
