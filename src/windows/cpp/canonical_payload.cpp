#include "krypton/updater/windows/canonical_payload.hpp"

#include "krypton/updater/content_paths.hpp"
#include "krypton/updater/content_release.hpp"
#include "krypton/updater/release_manifest.hpp"
#include "krypton/updater/windows/locked_file.hpp"
#include "krypton/updater/windows/release_security.hpp"

#include <windows.h>

#include <Poco/SHA2Engine.h>

#include <format>
#include <set>
#include <system_error>
#include <utility>

namespace kr::updater::windows {

std::expected<ManifestVerifier, std::string>
VerifyPackageInventory(std::string_view manifest, std::string_view signature) {
  if (!VerifyReleaseSignature(manifest, signature))
    return std::unexpected("The package inventory signature is invalid.");
  auto [parsed, error] = ManifestVerifier::ParseJson(manifest);
  if (!parsed)
    return std::unexpected(std::string(ManifestErrorToString(error)));
  ManifestVerifier inventory;
  if (!inventory.LoadManifest(std::move(*parsed)))
    return std::unexpected("The package inventory has duplicate paths.");
  return inventory;
}

bool VerifyPayloadFiles(const std::filesystem::path &directory,
                        const ManifestVerifier &inventory,
                        bool allow_missing_prerequisites) {
  namespace fs = std::filesystem;
  if (!inventory.Manifest() || !VersionManager::IsPlainDirectory(directory))
    return false;
  std::error_code error;
  std::set<std::string> seen;
  for (auto it = fs::recursive_directory_iterator(directory, error);
       !error && it != fs::recursive_directory_iterator();
       it.increment(error)) {
    const auto attributes = GetFileAttributesW(it->path().c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
      return false;
    if (attributes & FILE_ATTRIBUTE_DIRECTORY)
      continue;
    const auto relative =
        it->path().lexically_relative(directory).generic_u8string();
    const auto *expected = inventory.GetEntry(
        {reinterpret_cast<const char *>(relative.data()), relative.size()});
    const auto lock = LockFileForVerification(it->path());
    if (!expected || !lock || !seen.insert(expected->relative_path).second ||
        !FileMatches(it->path(), expected->size_bytes, expected->sha256))
      return false;
  }
  if (error)
    return false;
  for (const auto &file : inventory.Manifest()->files) {
    if (!seen.contains(file.relative_path) &&
        (!allow_missing_prerequisites ||
         !IsContentPrerequisite(file.relative_path)))
      return false;
  }
  return true;
}

std::string DecodePackageSignature(std::string_view hex) {
  if (hex.size() != 128)
    return {};
  const auto nibble = [](char ch) -> unsigned {
    if (ch >= '0' && ch <= '9')
      return ch - '0';
    return ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : 16;
  };
  std::string value;
  value.reserve(64);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    const auto high = nibble(hex[i]);
    const auto low = nibble(hex[i + 1]);
    if (high >= 16 || low >= 16)
      return {};
    value.push_back(static_cast<char>(high * 16 + low));
  }
  return value;
}

std::string ManifestIdentity(std::string_view manifest) {
  Poco::SHA2Engine hash;
  hash.update(manifest.data(), manifest.size());
  return Poco::DigestEngine::digestToHex(hash.digest());
}

std::filesystem::path PendingPayloadPath(const std::filesystem::path &cache,
                                         const SignedRelease &release) {
  return cache / "pending-payload" / ManifestIdentity(release.package_manifest);
}

std::expected<void, std::string>
CheckDeltaResources(const std::filesystem::path &volume,
                    std::uint64_t additional_bytes) {
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof(memory);
  constexpr auto kPhysicalReserve = 1024ull * 1024 * 1024;
  constexpr auto kCommitReserve = 256ull * 1024 * 1024;
  if (!GlobalMemoryStatusEx(&memory) ||
      memory.ullAvailPhys < kPhysicalReserve ||
      memory.ullAvailPageFile < kCommitReserve)
    return std::unexpected("Delta skipped: needs 1 GiB available RAM and 256 "
                           "MiB available commit.");
  std::error_code error;
  const auto free = std::filesystem::space(volume, error);
  if (error || free.available < additional_bytes)
    return std::unexpected(
        std::format("Delta skipped: needs {} bytes free for reconstruction.",
                    additional_bytes));
  return {};
}

} // namespace kr::updater::windows
