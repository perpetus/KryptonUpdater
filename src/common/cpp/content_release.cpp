#include "krypton/updater/content_release.hpp"
#include "krypton/updater/build_target.hpp"
#include "krypton/updater/content_paths.hpp"

#include "krypton/updater/manifest_verifier.hpp"
#include "release_fields.hpp"

#include <Poco/JSON/Array.h>

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace kr::updater {

bool IsContentPathSafe(std::string_view path) {
  if (path.empty() || path.size() > 240)
    return false;
  while (!path.empty()) {
    const auto slash = path.find('/');
    const auto part = path.substr(0, slash);
    if (part.empty() || part.ends_with('.') || part.ends_with(' ') ||
        part.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTU"
                               "VWXYZ0123456789_. -") != part.npos)
      return false;
    auto stem = std::string(part.substr(0, part.find('.')));
    while (stem.ends_with(' '))
      stem.pop_back();
    for (auto &ch : stem)
      ch = ContentAsciiLower(ch);
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
        (stem.size() == 4 &&
         (stem.starts_with("com") || stem.starts_with("lpt")) &&
         stem.back() >= '0' && stem.back() <= '9'))
      return false;
    if (slash == path.npos)
      return true;
    path.remove_prefix(slash + 1);
  }
  return false;
}

bool IsContentPrerequisite(std::string_view path) {
  return std::ranges::contains(kPrerequisiteInstallers, path);
}

namespace {
std::vector<ContentBaseFile> ParseBaseFiles(const Poco::JSON::Object &entry,
                                            std::string_view version) {
  const auto files = entry.getArray("base_files");
  if (!files || files->size() > 8192)
    throw std::runtime_error("Invalid signed delta base file list.");
  std::set<std::string> sources;
  std::map<std::string, std::pair<std::uint64_t, std::string>> paths;
  std::vector<ContentBaseFile> result;
  result.reserve(files->size());
  const auto version_directory = std::string(version) + '/';
  for (unsigned index = 0; index < files->size(); ++index) {
    const auto node = files->getObject(index);
    if (!node)
      throw std::runtime_error("Invalid signed delta base file.");
    ContentBaseFile file{node->getValue<std::string>("source"),
                         node->getValue<std::string>("path"),
                         node->getValue<std::string>("sha256"),
                         node->getValue<Poco::UInt64>("size")};
    if (!IsContentPathSafe(file.source) || !IsContentPathSafe(file.path) ||
        (!file.source.starts_with("member/") &&
         !file.source.starts_with("loose/")) ||
        (file.path.contains('/') &&
         !file.path.starts_with(version_directory)) ||
        !release_fields::IsDigest(file.sha256) ||
        file.size > kMaxCanonicalPayload || !sources.insert(file.source).second)
      throw std::runtime_error(
          "Invalid signed installed file path or identity.");
    auto folded = file.path;
    for (auto &ch : folded)
      ch = ContentAsciiLower(ch);
    const auto expected = std::pair(file.size, file.sha256);
    const auto [previous, inserted] = paths.try_emplace(folded, expected);
    if (!inserted && previous->second != expected)
      throw std::runtime_error("Conflicting signed installed file aliases.");
    result.push_back(std::move(file));
  }
  return result;
}

std::vector<ContentPrerequisite>
ParsePrerequisites(const Poco::JSON::Object &root,
                   const ManifestVerifier &inventory) {
  const auto list = root.getArray("prerequisites");
  if (!list || list->size() != kPrerequisiteInstallers.size())
    throw std::runtime_error("The signed prerequisite list is incomplete.");
  std::set<std::string> names;
  std::vector<ContentPrerequisite> result;
  for (unsigned index = 0; index < list->size(); ++index) {
    const auto item = list->getObject(index);
    if (!item)
      throw std::runtime_error("Invalid signed prerequisite.");
    ContentPrerequisite pin{item->getValue<std::string>("path"),
                            item->getValue<std::string>("url"),
                            item->getValue<std::string>("sha256"),
                            item->getValue<Poco::UInt64>("size")};
    const auto *expected = inventory.GetEntry(pin.path);
    if (!IsContentPrerequisite(pin.path) || !expected || !pin.size ||
        pin.size != expected->size_bytes || pin.sha256 != expected->sha256 ||
        !names.insert(pin.path).second || pin.url.size() > 2048 ||
        pin.url.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQR"
                                  "STUVWXYZ0123456789:/%._-") != pin.url.npos ||
        (!pin.url.starts_with("https://aka.ms/windowsappsdk/") &&
         !pin.url.starts_with("https://download.microsoft.com/download/") &&
         !pin.url.starts_with(
             "https://download.visualstudio.microsoft.com/download/")))
      throw std::runtime_error("Invalid signed prerequisite identity or URL.");
    result.push_back(std::move(pin));
  }
  return result;
}

void ParseStoredInventory(const Poco::JSON::Object &root,
                          const ManifestVerifier &full,
                          ContentRelease &release) {
  const auto stored = root.getObject("stored_payload");
  if (!stored)
    throw std::runtime_error(
        "The release is missing the signed stored inventory.");
  release.stored_manifest = stored->getValue<std::string>("manifest");
  release.stored_signature = stored->getValue<std::string>("signature");
  if (release.stored_signature.size() != 128 ||
      !release_fields::IsDigest(release.stored_signature.substr(0, 64)) ||
      !release_fields::IsDigest(release.stored_signature.substr(64)))
    throw std::runtime_error("Invalid stored package signature.");
  auto parsed = ManifestVerifier::ParseJson(release.stored_manifest);
  if (!parsed.first || parsed.first->version != full.Manifest()->version ||
      parsed.first->files.size() != full.Manifest()->files.size())
    throw std::runtime_error(
        "Stored and full package versions or inventories differ.");
  ManifestVerifier unique;
  if (!unique.LoadManifest(std::move(*parsed.first)))
    throw std::runtime_error("The stored inventory has duplicate paths.");
  for (const auto &file : unique.Manifest()->files) {
    const auto *expected = full.GetEntry(file.relative_path);
    if (!expected || !IsContentPathSafe(file.relative_path) ||
        !release_fields::IsDigest(file.sha256) ||
        (file.relative_path != "krypton.7z" &&
         (file.size_bytes != expected->size_bytes ||
          file.sha256 != expected->sha256)) ||
        file.size_bytes > kMaxCanonicalPayload - release.stored_payload_size)
      throw std::runtime_error(
          "Stored and full inventories differ outside the native archive.");
    release.stored_payload_size += file.size_bytes;
  }
}

} // namespace

std::expected<ContentRelease, std::string>
ParseContentRelease(std::string_view json, std::string_view repository,
                    std::uint64_t now, bool allow_expired) {
  try {
    const auto root = release_fields::Parse(json, true);
    if (!root || !release_fields::IsDigest(
                     root->getValue<std::string>("installed_inventory_sha256")))
      return std::unexpected("Invalid signed installed inventory identity.");
    ContentRelease release;
    release.transport =
        release_fields::ParseCommon(*root, 2, repository, now, allow_expired);
    if (root->optValue<std::string>(
            "processor", std::string(kUnnamedProcessor)) != kBuildProcessor)
      return std::unexpected("The signed release is for another processor.");
    const auto target_version = ParseBrowserVersion(release.transport.version);
    const auto [inventory, error] =
        ManifestVerifier::ParseJson(release.transport.package_manifest);
    if (!inventory)
      return std::unexpected(std::string(ManifestErrorToString(error)));
    for (const auto &file : inventory->files) {
      if (file.size_bytes > kMaxCanonicalPayload - release.payload_size ||
          !release_fields::IsDigest(file.sha256))
        return std::unexpected("Invalid canonical payload size or hash.");
      release.payload_size += file.size_bytes;
      auto path = file.relative_path;
      for (auto &ch : path)
        ch = ContentAsciiLower(ch);
      if (path == "helium.7z")
        return std::unexpected("A v2 release contains a bridge archive.");
    }
    ManifestVerifier verifier;
    if (!verifier.LoadManifest(*inventory) || !verifier.HasFile("krypton.7z") ||
        !verifier.HasFile("setup.exe") ||
        !verifier.HasFile("chromium-install.manifest") ||
        !verifier.HasFile("prerequisites/requirements.manifest"))
      return std::unexpected("The canonical package inventory is incomplete.");

    release.prerequisites = ParsePrerequisites(*root, verifier);
    const auto deltas = root->getArray("deltas");
    if (!deltas || deltas->size() > 4)
      return std::unexpected("Invalid content delta list.");
    if (!deltas->empty())
      ParseStoredInventory(*root, verifier, release);
    else if (root->has("stored_payload"))
      return std::unexpected("An unused stored inventory was supplied.");
    for (unsigned index = 0; index < deltas->size(); ++index) {
      const auto entry = deltas->getObject(index);
      if (!entry)
        return std::unexpected("Malformed content delta descriptor.");
      if (entry->getValue<std::string>("algorithm") != kContentDeltaAlgorithm)
        continue; // A later algorithm can still use the authenticated full
                  // update.
      ContentDelta delta;
      delta.asset = release_fields::ParseAsset(entry, ".delta");
      delta.base_version = entry->getValue<std::string>("base_version");
      delta.base_manifest_sha256 =
          entry->getValue<std::string>("base_manifest_sha256");
      const auto base_version = ParseBrowserVersion(delta.base_version);
      const auto unpacked = entry->getValue<Poco::Int64>("unpacked_size");
      if (!base_version || *base_version >= *target_version ||
          !release_fields::IsDigest(delta.base_manifest_sha256) ||
          unpacked <= 0 ||
          static_cast<std::uint64_t>(unpacked) > kMaxContentDeltaUnpacked ||
          delta.asset.size >= release.transport.full.size)
        return std::unexpected("Invalid content delta base or size.");
      delta.unpacked_size = static_cast<std::uint64_t>(unpacked);
      delta.base_files = ParseBaseFiles(*entry, delta.base_version);
      release.deltas.push_back(std::move(delta));
    }
    return release;
  } catch (const std::runtime_error &error) {
    return std::unexpected(error.what());
  } catch (const std::exception &) {
    return std::unexpected("Malformed signed v2 release metadata.");
  }
}

} // namespace kr::updater
