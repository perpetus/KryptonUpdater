#pragma once

#include "krypton/updater/windows/locked_file.hpp"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <expected>
#include <limits>
#include <string>
#include <string_view>

namespace kr::updater::windows {

namespace update_file {
inline DWORD ReplaceOpenFile(const std::filesystem::path &temporary,
                             const std::filesystem::path &file) {
  ScopedFileHandle handle(
      CreateFileW(temporary.c_str(), GENERIC_WRITE | DELETE,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (handle.get() == INVALID_HANDLE_VALUE || !FlushFileBuffers(handle.get()))
    return GetLastError();

  std::error_code error;
  const auto destination = std::filesystem::absolute(file, error);
  if (error)
    return ERROR_INVALID_NAME;
  const auto &name = destination.native();
  const size_t name_bytes = name.size() * sizeof(wchar_t);
  const size_t info_bytes =
      offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t);
  auto buffer = std::make_unique<std::byte[]>(info_bytes);
  auto *info = reinterpret_cast<FILE_RENAME_INFO *>(buffer.get());
  info->Flags =
      FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
  info->FileNameLength = static_cast<DWORD>(name_bytes);
  std::memcpy(info->FileName, name.c_str(), name_bytes + sizeof(wchar_t));
  if (SetFileInformationByHandle(handle.get(), FileRenameInfoEx, info,
                                 static_cast<DWORD>(info_bytes)))
    return ERROR_SUCCESS;
  return GetLastError();
}

inline bool IsBlockedTarget(const std::filesystem::path &file, DWORD error) {
  if (error != ERROR_ACCESS_DENIED)
    return false;
  const DWORD attrs = GetFileAttributesW(file.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY));
}

} // namespace update_file

[[nodiscard]] inline std::expected<void, std::string>
WriteUpdateFile(const std::filesystem::path &file, std::string_view value) {
  static std::atomic_uint64_t sequence{};
  auto temporary = file;
  temporary +=
      L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
      std::to_wstring(GetTickCount64()) + L"." +
      std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)) +
      L".tmp";
  ScopedFileHandle stream(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0,
                                      nullptr, CREATE_NEW,
                                      FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (stream.get() == INVALID_HANDLE_VALUE)
    return std::unexpected("Could not create the update temporary file.");
  DWORD written{};
  const bool complete =
      value.size() <= std::numeric_limits<DWORD>::max() &&
      WriteFile(stream.get(), value.data(), static_cast<DWORD>(value.size()),
                &written, nullptr) &&
      written == value.size() && FlushFileBuffers(stream.get());
  stream.reset();
  if (complete) {
    constexpr DWORD delays[] = {0, 25, 50, 75, 100};
    for (const DWORD delay : delays) {
      if (delay)
        Sleep(delay);
      const auto error = update_file::ReplaceOpenFile(temporary, file);
      if (!error)
        return {};
      if (update_file::IsBlockedTarget(file, error))
        break;
      if (MoveFileExW(temporary.c_str(), file.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return {};
      const auto move_error = GetLastError();
      if (move_error != ERROR_SHARING_VIOLATION &&
          move_error != ERROR_ACCESS_DENIED)
        break;
    }
  }
  DeleteFileW(temporary.c_str());
  return std::unexpected("Could not persist verified update metadata.");
}

} // namespace kr::updater::windows
