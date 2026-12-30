#pragma once

#include "krypton/updater/windows/channel_head.hpp"
#include "krypton/updater/windows/locked_file.hpp"

#include <filesystem>
#include <memory>

namespace kr::updater::windows {

[[nodiscard]] std::expected<ScopedFileHandle, unsigned long>
OpenUpdateLock(const std::filesystem::path &path, bool retry);

class UpdateFloor {
public:
  [[nodiscard]] static std::expected<UpdateFloor, unsigned long>
  Lock(const std::filesystem::path &cache, std::uint64_t now,
       bool retry = false);

  [[nodiscard]] bool Allows(const ChannelHead &head, std::string_view envelope,
                            const BrowserVersion &installed) const;
  [[nodiscard]] bool Allows(const SignedRelease &release,
                            std::string_view original_json) const;
  [[nodiscard]] bool SaveHead(std::string_view envelope) const;
  [[nodiscard]] const std::string &head_bytes() const { return head_bytes_; }
  [[nodiscard]] std::uint64_t head_sequence() const {
    return head_ ? head_->sequence : 0;
  }

private:
  ScopedFileHandle lock_;
  std::filesystem::path cache_;
  std::optional<ChannelHead> head_;
  std::optional<SignedRelease> release_;
  std::string head_bytes_;
  bool copies_agree_{};
  std::string release_json_;
};

} // namespace kr::updater::windows
