#include "krypton/updater/windows/update_origin.hpp"

#include "krypton/updater/build_target.hpp"
#include "krypton/updater/windows/content_update.hpp"
#include "krypton/updater/windows/release_security.hpp"
#include "krypton/updater/windows/release_trust.hpp"
#include "krypton/updater/windows/update_floor.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <random>

namespace kr::updater::windows {
namespace {
struct Origin {
  std::string_view base;
  bool content_addressed;
};
constexpr std::array kReleaseOrigins{Origin{"https://dl.krypton.run", true},
                                     Origin{"https://github.com", false}};

std::string PrimaryPath(std::string_view origin, std::string_view path) {
  return std::format("{}/windows/{}/{}", origin, kBuildProcessor, path);
}

std::string DownloadPath(std::string_view origin, std::string_view tag,
                         std::string_view asset) {
  const auto route = tag.empty() ? std::string("latest/download")
                                 : std::format("download/{}", tag);
  return std::format("{}/{}/releases/{}/{}", origin, kReleaseRepository, route,
                     asset);
}
} // namespace

std::expected<DiscoveredHead, std::string>
DiscoverChannelHead(HttpDownloader &http, std::uint64_t now, bool no_cache,
                    std::stop_token stop, std::string_view cached,
                    std::string_view etag, const AcceptDiscoveredHead &accept) {
  for (const auto &[origin, primary] : kReleaseOrigins) {
    const auto url =
        primary ? PrimaryPath(origin, "stable/head")
                : DownloadPath(origin, {},
                               std::format("KryptonUpdate-head-win-{}.bin",
                                           kBuildProcessor));
    const auto deadline = primary
                              ? std::optional(std::chrono::steady_clock::now() +
                                              std::chrono::seconds(4))
                              : std::nullopt;
    auto response = http.GetResponse(url, kChannelHeadLimit, stop,
                                     primary ? etag : std::string_view{},
                                     no_cache, deadline);
    const auto checked =
        [&](std::string_view envelope,
            std::string_view tag) -> std::optional<DiscoveredHead> {
      auto head = ParseChannelHead(envelope, now);
      if (!head)
        return std::nullopt;
      DiscoveredHead found{std::move(*head), std::string(envelope),
                           std::string(tag), primary};
      if (accept && !accept(found))
        return std::nullopt;
      return found;
    };
    if (response && response->status == 304) {
      if (primary && !no_cache && !etag.empty()) {
        if (auto usable = checked(cached, etag))
          return std::move(*usable);
      }
      response =
          http.GetResponse(url, kChannelHeadLimit, stop, {}, true, deadline);
    }
    if (response && response->status == 200) {
      if (auto usable = checked(response->body, response->etag))
        return std::move(*usable);
    }
  }
  return std::unexpected("Could not verify a signed update head.");
}

std::expected<ReleaseDetails, std::string>
FetchReleaseDetails(HttpDownloader &http, std::uint64_t now,
                    const ChannelHead *head, std::stop_token stop) {
  const auto tag =
      head ? std::format("v{}", head->version_text) : std::string();
  for (const auto &[origin, primary] : kReleaseOrigins) {
    std::string json;
    std::string signature;
    if (primary) {
      if (!head)
        continue;
      const auto url = PrimaryPath(
          origin, std::format("meta/{}.signed", head->release_sha256));
      auto bundled = http.GetResponse(url, 16 * 1024 * 1024 + 64, stop);
      if (!bundled || bundled->status != 200 || bundled->body.size() <= 64)
        continue;
      json = bundled->body.substr(64);
      signature = bundled->body.substr(0, 64);
    } else {
      const auto url = DownloadPath(origin, tag, kContentReleaseMetadata);
      auto bytes = http.GetResponse(url, 16 * 1024 * 1024, stop, {}, true);
      if (!bytes || bytes->status != 200)
        continue;
      auto proof = http.GetResponse(url + ".sig", 64, stop, {}, true);
      if (!proof || proof->status != 200)
        continue;
      json = std::move(bytes->body);
      signature = std::move(proof->body);
    }
    if (!VerifyReleaseSignature(json, signature))
      continue;
    auto parsed = ParseVerifiedContentRelease(json, now);
    if (!parsed ||
        (head && !MatchesChannelHead(*head, parsed->transport, json)))
      continue;
    return ReleaseDetails{std::move(parsed->transport), std::move(json),
                          std::move(signature)};
  }
  return std::unexpected("Could not verify the signed release manifest.");
}

namespace {
std::expected<void, std::string>
FetchAsset(HttpDownloader &http, const SignedRelease &release,
           const SignedAsset &asset, const std::filesystem::path &partial,
           const DownloadProgressCallback &progress, std::stop_token stop) {
  auto addresses = asset.urls;
  if (addresses.empty()) {
    for (const auto &[origin, primary] : kReleaseOrigins) {
      if (!primary)
        addresses.push_back(DownloadPath(origin, release.tag, asset.name));
    }
  } else if (addresses.size() > 1) {
    std::mt19937 random(std::random_device{}());
    std::ranges::shuffle(addresses, random);
  }
  if (FileMatches(partial, asset.size, asset.sha256))
    return {};
  for (const auto &url : addresses) {
    if (stop.stop_requested())
      break;
    std::error_code error;
    const auto before = std::filesystem::file_size(partial, error);
    const bool resumed = !error && before > 0 && before < asset.size;
    auto result =
        http.DownloadToFile(url, partial, progress, stop, asset.size, true);
    if (!result || result->bytes_downloaded != asset.size)
      continue;
    if (result->sha256_hex == asset.sha256)
      return {};
    std::filesystem::remove(partial, error);
    if (error)
      break;
    if (resumed && !stop.stop_requested()) {
      // A mismatching prefix must not prevent this mirror from serving a full
      // copy.
      result =
          http.DownloadToFile(url, partial, progress, stop, asset.size, true);
      if (result && result->bytes_downloaded == asset.size) {
        if (result->sha256_hex == asset.sha256)
          return {};
        std::filesystem::remove(partial, error);
        if (error)
          break;
      }
    }
  }
  return std::unexpected(
      stop.stop_requested() ? "Update download cancelled."
                            : "No download address supplied the signed asset.");
}

} // namespace

std::expected<void, std::string> DownloadUpdateAsset(
    HttpDownloader &http, const SignedRelease &release,
    const SignedAsset &asset, const std::filesystem::path &packages,
    const std::filesystem::path &destination,
    const DownloadProgressCallback &progress, std::stop_token stop) {
  if (!VersionManager::IsPlainDirectory(packages))
    return std::unexpected("Could not open the update package cache.");
  const auto lock =
      OpenUpdateLock(packages / (asset.sha256 + ".download.lock"), true);
  if (!lock)
    return std::unexpected("The signed asset is already being downloaded.");
  if (FileMatches(destination, asset.size, asset.sha256))
    return {};
  const auto partial = packages / (asset.sha256 + ".download.part");
  const auto downloaded =
      FetchAsset(http, release, asset, partial, progress, stop);
  if (!downloaded)
    return std::unexpected(downloaded.error());
  if (MoveFileExW(partial.c_str(), destination.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    return {};
  if (GetLastError() == ERROR_NOT_SAME_DEVICE &&
      CopyFileW(partial.c_str(), destination.c_str(), FALSE) &&
      FileMatches(destination, asset.size, asset.sha256)) {
    DeleteFileW(partial.c_str());
    return {};
  }
  return std::unexpected("Could not commit the verified download.");
}

} // namespace kr::updater::windows
