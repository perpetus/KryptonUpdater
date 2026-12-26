#pragma once

#include <filesystem>
#include <system_error>

namespace kr::updater::windows {

// The names of the browser's own files in an installation. Current releases
// install krypton.exe and krypton.dll. Earlier ones installed chrome.exe and
// chrome.dll, and this updater still has to update, reopen and remove those.

// The program that starts the browser.
[[nodiscard]] std::filesystem::path
BrowserProgram(const std::filesystem::path &application);

// The library that holds the browser, inside one version directory.
[[nodiscard]] std::filesystem::path
BrowserLibrary(const std::filesystem::path &version_directory);

// Whether setup left a new program beside the open browser, to be swapped in
// when it next starts. Check `error` first, as with std::filesystem::exists.
[[nodiscard]] bool HasWaitingProgram(const std::filesystem::path &application,
                                     std::error_code &error);

// Whether a process with this file name can belong to the browser. The caller
// must still check that its full path is inside the installation.
[[nodiscard]] bool IsBrowserProcessName(const wchar_t *name) noexcept;

} // namespace kr::updater::windows
