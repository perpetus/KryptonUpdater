#include "krypton/updater/windows/content_update.hpp"

#include "krypton/updater/archive_extractor.hpp"
#include "krypton/updater/content_release.hpp"
#include "krypton/updater/windows/canonical_payload.hpp"
#include "krypton/updater/windows/content_delta.hpp"
#include "krypton/updater/windows/content_prerequisites.hpp"
#include "krypton/updater/windows/install_cleanup.hpp"
#include "krypton/updater/windows/release_security.hpp"
#include "krypton/updater/windows/release_trust.hpp"

#include <windows.h>

#include <format>
#include <system_error>
#include <utility>

namespace kr::updater::windows {
namespace {
namespace fs = std::filesystem;

bool CreatePlainDirectory(const fs::path &directory) {
  std::error_code error;
  fs::create_directories(directory, error);
  return !error && VersionManager::IsPlainDirectory(directory);
}

bool HexName(std::string_view name) {
  return name.size() == 64 &&
         name.find_first_not_of("0123456789abcdef") == name.npos;
}

std::expected<ManifestVerifier, std::string>
VerifyStored(const ContentRelease &release) {
  return VerifyPackageInventory(
      release.stored_manifest,
      DecodePackageSignature(release.stored_signature));
}

} // namespace

std::expected<ContentRelease, std::string>
ParseVerifiedContentRelease(std::string_view metadata, std::uint64_t now,
                            bool allow_expired) {
  auto release =
      ParseContentRelease(metadata, kReleaseRepository, now, allow_expired);
  if (!release)
    return release;
  const auto &transport = release->transport;
  if (!VerifyReleaseSignature(
          transport.package_manifest,
          DecodePackageSignature(transport.package_signature)) ||
      (!release->stored_manifest.empty() &&
       !VerifyReleaseSignature(
           release->stored_manifest,
           DecodePackageSignature(release->stored_signature))))
    return std::unexpected(
        "A signed release package inventory failed signature verification.");
  return release;
}

std::expected<SignedRelease, std::string>
ParseAnySignedRelease(std::string_view metadata, std::uint64_t now,
                      bool allow_expired) {
  auto content = ParseVerifiedContentRelease(metadata, now, allow_expired);
  if (content)
    return std::move(content->transport);
  auto legacy =
      ParseSignedRelease(metadata, kReleaseRepository, now, allow_expired);
  if (legacy)
    return legacy;
  return std::unexpected(content.error());
}

bool RetainPreparedPayload(const fs::path &cache, const fs::path &payload,
                           const SignedRelease &release) {
  const auto target = PendingPayloadPath(cache, release);
  if (!CreatePlainDirectory(target.parent_path()))
    return false;
  std::error_code error;
  if (fs::exists(target, error)) {
    if (!VersionManager::RemoveOwnedDirectory(target.parent_path(), target))
      return false;
  } else if (error) {
    return false;
  }
  return MoveFileExW(payload.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) !=
         FALSE;
}

void ClearCompletedContentUpdate(const fs::path &cache) noexcept {
  try {
    const auto payloads = cache / "pending-payload";
    std::error_code error;
    if (VersionManager::IsPlainDirectory(payloads)) {
      for (auto entry = fs::directory_iterator(payloads, error);
           !error && entry != fs::directory_iterator();
           entry.increment(error)) {
        const auto name = entry->path().filename().string();
        if (HexName(name))
          (void)VersionManager::RemoveOwnedDirectory(payloads, entry->path());
      }
    }
    const auto packages = cache / "packages";
    if (!VersionManager::IsPlainDirectory(packages))
      return;
    for (auto entry = fs::directory_iterator(packages, error);
         !error && entry != fs::directory_iterator(); entry.increment(error)) {
      const auto name = entry->path().filename().string();
      if (name.size() <= 64 || !HexName(name.substr(0, 64)))
        continue;
      const std::string_view suffix(name.data() + 64, name.size() - 64);
      if (suffix == ".7z" || suffix == ".7z.manifest.json" ||
          suffix == ".7z.manifest.json.sig" || suffix == ".delta" ||
          suffix == ".7z.part" || suffix == ".delta.part")
        (void)VersionManager::RemoveOwnedFile(packages, entry->path());
    }
  } catch (...) {
    // Keep a confirmed install successful even if cleanup has to wait.
  }
}

void ClearObsoleteContentUpdate(const fs::path &cache,
                                const SignedRelease &release) noexcept {
  try {
    if (release.schema != 2)
      return;
    (void)VersionManager::RemoveOwnedDirectory(
        cache / "pending-payload", PendingPayloadPath(cache, release));
  } catch (...) {
    // Retry cleanup on the next update check.
  }
}

void ClearOfflineContentUpdate(const fs::path &cache) noexcept {
  try {
    if (!VersionManager::IsPlainDirectory(cache))
      return;
    const ScopedFileHandle lock(CreateFileW(
        (cache / "worker.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0,
        nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (lock.get() == INVALID_HANDLE_VALUE)
      return;
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(lock.get(), FileAttributeTagInfo, &info,
                                      sizeof(info)) ||
        (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
      return;
    std::error_code error;
    if (!fs::exists(cache / "pending.signed", error) && !error)
      ClearCompletedContentUpdate(cache);
  } catch (...) {
    // Offline setup already verified the new installation.
  }
}

std::expected<void, std::string> StageSignedContent(
    std::string_view metadata, std::string_view installed_version,
    const fs::path &application, const fs::path &cache, bool require_delta,
    std::uint64_t now, const ContentDownload &download, const ContentLog &log,
    bool full_only) {
  const auto release = ParseVerifiedContentRelease(metadata, now);
  if (!release)
    return std::unexpected(release.error());
  const auto &transport = release->transport;
  const auto inventory = VerifyPackageInventory(
      transport.package_manifest,
      DecodePackageSignature(transport.package_signature));
  if (!inventory)
    return std::unexpected(inventory.error());
  const auto ready = PendingPayloadPath(cache, transport);
  if (!full_only && !require_delta && VerifyPayloadFiles(ready, *inventory))
    return {};
  const auto stored = VerifyStored(*release);
  if (!full_only && stored && VerifyPayloadFiles(ready, *stored, true))
    return {};
  if (!stored && !release->deltas.empty())
    log("Stored delta inventory verification failed; using the signed full "
        "update.");
  for (const auto &delta : release->deltas) {
    if (full_only || !stored)
      break;
    if (delta.base_version != installed_version)
      continue;
    constexpr auto kDownloadReserve = 128ull * 1024 * 1024;
    if (const auto resources = CheckDeltaResources(
            cache, release->stored_payload_size + delta.asset.size +
                       delta.unpacked_size + kDownloadReserve);
        !resources) {
      log(resources.error());
      break;
    }
    const auto workspace = TemporaryInstallDirectory::CreateIn(cache);
    if (!workspace) {
      log(workspace.error());
      break;
    }
    const auto patch = workspace->path() / "update.delta";
    if (const auto fetched = download(delta.asset, patch); !fetched) {
      log(fetched.error());
      continue;
    }
    const auto reconstructed = ReconstructContentPayload(
        *release, delta, application, patch, workspace->path());
    if (!reconstructed) {
      log(reconstructed.error());
      continue;
    }
    const auto payload = workspace->path() / "payload";
    const auto fetch_runtime = MakeContentPrerequisiteFetch(*release, payload);
    const auto prefetched = EnsureBrowserPrerequisites(
        payload, true, nullptr, {}, fetch_runtime, &*stored, true);
    if (!prefetched) {
      log(prefetched.error());
      continue;
    }
    if (RetainPreparedPayload(cache, payload, transport)) {
      log(std::format("Verified content delta reconstructed {} package bytes.",
                      release->stored_payload_size));
      return {};
    }
    log("Could not retain the verified content delta payload.");
  }
  if (require_delta)
    return std::unexpected("No signed content delta could be applied.");

  const auto workspace = TemporaryInstallDirectory::CreateIn(cache);
  if (!workspace)
    return std::unexpected(workspace.error());
  log("Using the full signed transport package.");
  const auto archive = workspace->path() / "full.7z";
  const auto fetched = download(transport.full, archive);
  if (!fetched)
    return std::unexpected(fetched.error());
  const auto lock = LockFileForVerification(archive);
  if (!lock ||
      !FileMatches(archive, transport.full.size, transport.full.sha256))
    return std::unexpected(
        "The downloaded full transport no longer matches its signature.");
  const auto payload = workspace->path() / "payload";
  ArchiveExtractor extractor;
  const auto extracted =
      extractor.ExtractArchive(archive, payload, &*inventory);
  if (extracted != ExtractionError::kNone ||
      !VerifyPayloadFiles(payload, *inventory))
    return std::unexpected(
        "The full package failed signed inventory verification.");
  if (!RetainPreparedPayload(cache, payload, transport))
    return std::unexpected(
        "Could not retain the verified full package payload.");
  return {};
}

std::expected<PreparedUpdatePayload, std::string> EnsurePreparedContent(
    const SignedRelease &release, std::string_view installed_version,
    const fs::path &application, const fs::path &cache, const fs::path &pending,
    bool require_delta, std::uint64_t now, const ContentDownload &download,
    const ContentLog &log) {
  const auto inventory =
      VerifyPackageInventory(release.package_manifest,
                             DecodePackageSignature(release.package_signature));
  if (!inventory)
    return std::unexpected(inventory.error());
  const auto envelope = ReadBoundedFile(pending, 16 * 1024 * 1024 + 64);
  if (!envelope || envelope->size() <= 64)
    return std::unexpected("Could not read staged release metadata.");
  const auto proof = std::string_view(*envelope).substr(0, 64);
  const auto metadata = std::string_view(*envelope).substr(64);
  if (!VerifyReleaseSignature(metadata, proof))
    return std::unexpected("The staged release signature is invalid.");
  const auto retry = ParseVerifiedContentRelease(metadata, now);
  if (!retry || retry->transport.version != release.version ||
      retry->transport.sequence != release.sequence ||
      retry->transport.full.sha256 != release.full.sha256 ||
      retry->transport.package_manifest != release.package_manifest)
    return std::unexpected("The staged release changed before full fallback.");
  const auto payload = PendingPayloadPath(cache, release);
  const auto stored = VerifyStored(*retry);
  if (stored && VerifyPayloadFiles(payload, *stored, true))
    return PreparedUpdatePayload{
        payload, retry->stored_manifest,
        DecodePackageSignature(retry->stored_signature), std::string(metadata)};
  if (require_delta)
    return std::unexpected("The staged content delta is no longer valid.");
  if (!VerifyPayloadFiles(payload, *inventory)) {
    log("Staged content verification failed; re-fetching the full update.");
    const auto fallback =
        StageSignedContent(metadata, installed_version, application, cache,
                           false, now, download, log, true);
    if (!fallback)
      return std::unexpected(fallback.error());
  }
  return PreparedUpdatePayload{
      payload, release.package_manifest,
      DecodePackageSignature(release.package_signature), std::string(metadata)};
}

} // namespace kr::updater::windows
