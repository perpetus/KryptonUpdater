#pragma once

#include <array>
#include <string_view>

namespace kr::updater {

// Every processor has releases of its own. A program takes only those for the
// processor it was built for, also where Windows could run the other kind.
#if defined(_M_ARM64)
inline constexpr std::string_view kBuildProcessor = "arm64";
inline constexpr char kContentReleaseMetadata[] =
    "KryptonUpdate-v2-win-arm64.json";
// The ARM browser has the C runtime linked in.
inline constexpr std::string_view kVisualCppInstaller = "";
inline constexpr std::string_view kWindowsAppRuntimeInstaller =
    "prerequisites/WindowsAppRuntimeInstall-arm64.exe";
inline constexpr std::array kPrerequisiteInstallers{
    kWindowsAppRuntimeInstaller};
#else
inline constexpr std::string_view kBuildProcessor = "x64";
inline constexpr char kContentReleaseMetadata[] =
    "KryptonUpdate-v2-win-x64.json";
inline constexpr std::string_view kVisualCppInstaller =
    "prerequisites/vc_redist.x64.exe";
inline constexpr std::string_view kWindowsAppRuntimeInstaller =
    "prerequisites/WindowsAppRuntimeInstall-x64.exe";
inline constexpr std::array kPrerequisiteInstallers{
    kVisualCppInstaller, kWindowsAppRuntimeInstaller};
#endif

// Releases from before ARM don't name their processor.
inline constexpr std::string_view kUnnamedProcessor = "x64";

} // namespace kr::updater
