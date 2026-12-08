#pragma once

#include "krypton/updater/manifest_verifier.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace kr::updater {
struct SignedRelease;
} // namespace kr::updater

namespace kr::updater::windows {

[[nodiscard]] std::expected<ManifestVerifier, std::string>
VerifyPackageInventory(std::string_view manifest, std::string_view signature);
[[nodiscard]] bool VerifyPayloadFiles(const std::filesystem::path &directory,
                                      const ManifestVerifier &inventory,
                                      bool allow_missing_prerequisites = false);
[[nodiscard]] std::string DecodePackageSignature(std::string_view hex);
[[nodiscard]] std::string ManifestIdentity(std::string_view manifest);
[[nodiscard]] std::filesystem::path
PendingPayloadPath(const std::filesystem::path &cache,
                   const SignedRelease &release);
[[nodiscard]] std::expected<void, std::string>
CheckDeltaResources(const std::filesystem::path &volume,
                    std::uint64_t additional_bytes);

} // namespace kr::updater::windows
