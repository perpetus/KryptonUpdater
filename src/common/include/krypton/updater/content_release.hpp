#pragma once

#include "krypton/updater/release_manifest.hpp"

namespace kr::updater {

inline constexpr char kContentReleaseMetadata[] =
    "KryptonUpdate-v2-win-x64.json";
inline constexpr char kContentDeltaAlgorithm[] = "zucchini-files-v1";
inline constexpr std::uint64_t kMaxContentDeltaUnpacked = 256ull * 1024 * 1024;
inline constexpr std::uint64_t kMaxCanonicalPayload = 2ull * 1024 * 1024 * 1024;

struct ContentBaseFile {
  std::string source;
  std::string path;
  std::string sha256;
  std::uint64_t size{};
};

struct ContentDelta {
  SignedAsset asset;
  std::string base_version;
  std::string base_manifest_sha256;
  std::uint64_t unpacked_size{};
  std::vector<ContentBaseFile> base_files;
};

struct ContentPrerequisite {
  std::string path;
  std::string url;
  std::string sha256;
  std::uint64_t size{};
};

struct ContentRelease {
  SignedRelease transport;
  std::vector<ContentDelta> deltas;
  std::vector<ContentPrerequisite> prerequisites;
  std::uint64_t payload_size{};
  std::string stored_manifest;
  std::string stored_signature;
  std::uint64_t stored_payload_size{};
};

// Parse schema 2 after verifying the signature over the original bytes.
[[nodiscard]] std::expected<ContentRelease, std::string>
ParseContentRelease(std::string_view json, std::string_view repository,
                    std::uint64_t now, bool allow_expired = false);

} // namespace kr::updater
