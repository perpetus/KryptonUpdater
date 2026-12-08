#pragma once

#include "krypton/updater/windows/install_cleanup.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>

namespace kr::updater::windows {

class ZucchiniPatchHelper {
public:
  [[nodiscard]] static std::expected<ZucchiniPatchHelper, std::string> Create();
  [[nodiscard]] std::expected<void, std::string>
  Apply(const std::filesystem::path &base, const std::filesystem::path &patch,
        const std::filesystem::path &output, std::uint64_t expected_size,
        DWORD timeout_ms) const;

private:
  ZucchiniPatchHelper(TemporaryInstallDirectory workspace,
                      std::filesystem::path executable, ScopedFileHandle lock);
  TemporaryInstallDirectory workspace_;
  std::filesystem::path executable_;
  ScopedFileHandle lock_;
};

} // namespace kr::updater::windows
