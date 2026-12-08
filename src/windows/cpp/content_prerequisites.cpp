#include "krypton/updater/windows/content_prerequisites.hpp"

#include "krypton/updater/content_release.hpp"
#include "krypton/updater/windows/http_downloader.hpp"
#include "krypton/updater/windows/version_manager.hpp"

#include <windows.h>

#include <algorithm>
#include <system_error>

namespace kr::updater::windows {

PrerequisiteFetch
MakeContentPrerequisiteFetch(const ContentRelease &release,
                             const std::filesystem::path &payload,
                             std::stop_token stop) {
  std::error_code error;
  const auto base =
      std::filesystem::absolute(payload, error).lexically_normal();
  if (error || !VersionManager::IsPlainDirectory(base))
    return
        [](const std::filesystem::path &) -> std::expected<void, std::string> {
          return std::unexpected(
              "Could not resolve the verified prerequisite directory.");
        };
  return [&release, base, stop](const std::filesystem::path &path)
             -> std::expected<void, std::string> {
    const auto relative =
        path.lexically_normal().lexically_relative(base).generic_string();
    const auto pin = std::ranges::find(release.prerequisites, relative,
                                       &ContentPrerequisite::path);
    if (pin == release.prerequisites.end() ||
        !VersionManager::IsPlainDirectory(path.parent_path()))
      return std::unexpected(
          "No signed download is available for the required runtime.");
    auto partial = path;
    partial += ".part";
    HttpDownloader downloader;
    const auto result =
        downloader.DownloadToFile(pin->url, partial, nullptr, stop, pin->size);
    if (!result || result->bytes_downloaded != pin->size ||
        result->sha256_hex != pin->sha256 ||
        !MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {
      (void)VersionManager::RemoveOwnedFile(path.parent_path(), partial);
      return std::unexpected(
          "The signed prerequisite could not be downloaded and verified.");
    }
    return {};
  };
}

} // namespace kr::updater::windows
