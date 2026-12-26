#include "krypton/updater/windows/browser_files.hpp"

#include <algorithm>
#include <array>
#include <cwchar>

namespace kr::updater::windows {
namespace {

// The current name when that file exists, otherwise the earlier one. A missing
// installation yields the earlier name, which the caller then fails to open.
std::filesystem::path CurrentOrEarlier(const std::filesystem::path &directory,
                                       const wchar_t *current,
                                       const wchar_t *earlier) {
  std::error_code error;
  auto file = directory / current;
  return std::filesystem::is_regular_file(file, error) ? file
                                                       : directory / earlier;
}

} // namespace

std::filesystem::path BrowserProgram(const std::filesystem::path &application) {
  return CurrentOrEarlier(application, L"krypton.exe", L"chrome.exe");
}

std::filesystem::path
BrowserLibrary(const std::filesystem::path &version_directory) {
  return CurrentOrEarlier(version_directory, L"krypton.dll", L"chrome.dll");
}

bool HasWaitingProgram(const std::filesystem::path &application,
                       std::error_code &error) {
  for (const auto *name : {L"new_krypton.exe", L"new_chrome.exe"}) {
    if (std::filesystem::exists(application / name, error) || error)
      return !error;
  }
  return false;
}

bool IsBrowserProcessName(const wchar_t *name) noexcept {
  static constexpr std::array kNames{
      L"krypton.exe",     L"krypton-helper.exe",
      L"chrome.exe",      L"old_krypton.exe",
      L"new_krypton.exe", L"old_chrome.exe",
      L"new_chrome.exe",  L"chrome_crashpad_handler.exe"};
  return std::ranges::any_of(kNames, [name](const wchar_t *known) {
    return _wcsicmp(name, known) == 0;
  });
}

} // namespace kr::updater::windows
