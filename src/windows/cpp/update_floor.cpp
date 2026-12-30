#include "krypton/updater/windows/update_floor.hpp"

#include "krypton/updater/windows/atomic_update_file.hpp"
#include "krypton/updater/windows/content_update.hpp"
#include "krypton/updater/windows/release_security.hpp"

#include <windows.h>

namespace kr::updater::windows {
namespace {
std::expected<std::string, unsigned long>
ReadCheckpoint(const std::filesystem::path &path, std::size_t limit) {
  const ScopedFileHandle input(CreateFileW(
      path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (input.get() == INVALID_HANDLE_VALUE) {
    const auto error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND)
      return std::string{};
    return std::unexpected(error);
  }
  LARGE_INTEGER size{};
  FILE_ATTRIBUTE_TAG_INFO attributes{};
  if (!GetFileInformationByHandleEx(input.get(), FileAttributeTagInfo,
                                    &attributes, sizeof(attributes)) ||
      !GetFileSizeEx(input.get(), &size))
    return std::unexpected(GetLastError());
  if ((attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
      size.QuadPart <= 0 || static_cast<std::uint64_t>(size.QuadPart) > limit)
    return std::string{};
  std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
  DWORD read{};
  if (!ReadFile(input.get(), bytes.data(), static_cast<DWORD>(bytes.size()),
                &read, nullptr))
    return std::unexpected(GetLastError());
  if (read != bytes.size())
    return std::string{};
  return bytes;
}

std::string_view SignedPart(std::string_view envelope) {
  return envelope.substr(0, envelope.size() - 64);
}
} // namespace

std::expected<ScopedFileHandle, unsigned long>
OpenUpdateLock(const std::filesystem::path &path, bool retry) {
  constexpr DWORD delays[] = {0, 15, 35, 70, 130};
  for (const auto delay : delays) {
    if (delay)
      Sleep(delay);
    ScopedFileHandle handle(
        CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (handle.get() != INVALID_HANDLE_VALUE)
      return handle;
    const auto error = GetLastError();
    if (!retry || error != ERROR_SHARING_VIOLATION)
      return std::unexpected(error);
  }
  return std::unexpected(ERROR_SHARING_VIOLATION);
}

std::expected<UpdateFloor, unsigned long>
UpdateFloor::Lock(const std::filesystem::path &cache, std::uint64_t now,
                  bool retry) {
  auto lock = OpenUpdateLock(cache / "channel-head-v1.lock", retry);
  if (!lock)
    return std::unexpected(lock.error());
  UpdateFloor floor;
  floor.lock_ = std::move(*lock);
  floor.cache_ = cache;

  for (const auto *name : {"channel-head-v1.bin", "channel-head-v1.backup"}) {
    auto candidate = ReadCheckpoint(cache / name, kChannelHeadLimit);
    if (!candidate)
      return std::unexpected(candidate.error());
    if (candidate->empty())
      continue;
    auto head = ParseChannelHead(*candidate, std::nullopt);
    if (!head)
      continue;
    if (floor.head_ && head->sequence == floor.head_->sequence) {
      if (SignedPart(*candidate) != SignedPart(floor.head_bytes_))
        return std::unexpected(ERROR_INVALID_DATA);
      floor.copies_agree_ = true;
    } else if (!floor.head_ || head->sequence > floor.head_->sequence) {
      floor.head_ = std::move(*head);
      floor.head_bytes_ = std::move(*candidate);
    }
  }
  const auto accepted =
      ReadCheckpoint(cache / "accepted.signed", 16 * 1024 * 1024 + 64);
  if (!accepted)
    return std::unexpected(accepted.error());
  if (accepted->size() > 64) {
    const std::string_view bytes(*accepted);
    const auto json = bytes.substr(64);
    if (VerifyReleaseSignature(json, bytes.substr(0, 64))) {
      if (auto release = ParseAnySignedRelease(json, now, true)) {
        floor.release_json_ = json;
        floor.release_ = std::move(*release);
      }
    }
  }
  return floor;
}

bool UpdateFloor::Allows(const ChannelHead &head, std::string_view envelope,
                         const BrowserVersion &installed) const {
  if (head.version < installed ||
      (head_ &&
       (head.sequence < head_->sequence || head.version < head_->version ||
        (head.sequence == head_->sequence &&
         SignedPart(envelope) != SignedPart(head_bytes_)))))
    return false;
  if (!release_)
    return true;
  const auto version = ParseBrowserVersion(release_->version);
  return version && head.version >= *version &&
         head.sequence >= release_->sequence &&
         (head.sequence != release_->sequence ||
          MatchesChannelHead(head, *release_, release_json_));
}

bool UpdateFloor::Allows(const SignedRelease &release,
                         std::string_view json) const {
  const auto version = ParseBrowserVersion(release.version);
  if (!version ||
      (head_ && (release.schema != 2 || release.sequence < head_->sequence ||
                 *version < head_->version ||
                 (release.sequence == head_->sequence &&
                  !MatchesChannelHead(*head_, release, json)))))
    return false;
  if (!release_)
    return true;
  const auto old_version = ParseBrowserVersion(release_->version);
  return old_version && release.schema >= release_->schema &&
         release.sequence >= release_->sequence && *version >= *old_version &&
         (release.sequence != release_->sequence || json == release_json_);
}

bool UpdateFloor::SaveHead(std::string_view envelope) const {
  if (copies_agree_ && SignedPart(envelope) == SignedPart(head_bytes_))
    return true;
  return WriteUpdateFile(cache_ / "channel-head-v1.backup", envelope) &&
         WriteUpdateFile(cache_ / "channel-head-v1.bin", envelope);
}

} // namespace kr::updater::windows
