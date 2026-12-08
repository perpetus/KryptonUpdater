#include "krypton/updater/updater_engine.hpp"

#include "krypton/updater/content_release.hpp"
#include "krypton/updater/windows/canonical_payload.hpp"
#include "krypton/updater/windows/chromium_install.hpp"
#include "krypton/updater/windows/content_prerequisites.hpp"
#include "krypton/updater/windows/content_update.hpp"
#include "krypton/updater/windows/native_package_archive.hpp"
#include "krypton/updater/windows/prerequisites.hpp"
#include "krypton/updater/windows/version_manager.hpp"

#include <windows.h>

#include <chrono>

namespace kr::updater {

bool UpdaterEngine::CheckPrerequisites(
    const std::filesystem::path &payload, const ManifestVerifier *inventory,
    const windows::PrerequisiteFetch &fetch) {
  if (options_.skip_prerequisites_for_testing)
    return true;
  state_machine_.ReportProgress(
      {0, 0, 0.0, 0.0f, "Checking Windows runtime prerequisites..."});
  const auto result = windows::EnsureBrowserPrerequisites(
      payload, options_.silent, nullptr,
      [this](std::string_view detail) {
        state_machine_.ReportProgress({0, 0, 0.0, 0.0f, std::string(detail)});
      },
      fetch, inventory);
  if (!result)
    state_machine_.ReportError(result.error());
  else if (cancelled_)
    state_machine_.ReportError("Installation canceled.");
  return result.has_value() && !cancelled_;
}

bool UpdaterEngine::InstallNative(const std::filesystem::path &payload,
                                  const ManifestVerifier &inventory) {
  state_machine_.ReportProgress({0, 0, 0.0, 0.0f, "Installing Krypton..."});
  if (options_.verify_only_for_testing)
    return true;
  const auto name = windows::SelectNativePackageArchive(
      inventory.HasFile(windows::kNativePackageArchive),
      inventory.HasFile(windows::kBridgePackageArchive));
  const auto *archive = inventory.GetEntry(name);
  if (!archive) {
    state_machine_.ReportError(
        "The native archive is absent from the signed inventory.");
    return false;
  }
  const auto result = windows::InstallChromiumBrowser(
      payload, *archive,
      {options_.create_desktop_shortcut, options_.create_start_menu_shortcut});
  if (!result) {
    state_machine_.ReportError(result.error());
    return false;
  }
  installed_executable_ = *result;
  options_.install_root = installed_executable_.parent_path();
  return true;
}

int UpdaterEngine::ExecutePreparedUpdate() {
  const auto &package = *options_.prepared_update;
  state_machine_.TransitionTo(UpdateState::kVerifying);
  const auto inventory =
      windows::VerifyPackageInventory(package.manifest, package.signature);
  if (!inventory || inventory->HasFile(windows::kBridgePackageArchive) ||
      !inventory->HasFile(windows::kNativePackageArchive) ||
      !inventory->HasFile("setup.exe") ||
      !inventory->HasFile("chromium-install.manifest") ||
      !inventory->HasFile("prerequisites/requirements.manifest")) {
    state_machine_.ReportError("Prepared package inventory is invalid.");
    return 1;
  }
  state_machine_.TransitionTo(UpdateState::kExtracting);
  if (!windows::VerifyPayloadFiles(package.directory, *inventory, true)) {
    state_machine_.ReportError("Prepared package files failed verification.");
    return 1;
  }
  state_machine_.TransitionTo(UpdateState::kInstalling);
  const auto now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  const auto release =
      windows::ParseVerifiedContentRelease(package.release_metadata, now);
  const auto matches = [&](std::string_view manifest,
                           std::string_view signature) {
    return package.manifest == manifest &&
           package.signature == windows::DecodePackageSignature(signature);
  };
  if (!release ||
      (!matches(release->transport.package_manifest,
                release->transport.package_signature) &&
       !matches(release->stored_manifest, release->stored_signature))) {
    state_machine_.ReportError(
        "Prepared release metadata is missing or no longer current.");
    return 1;
  }
  const auto fetch = windows::MakeContentPrerequisiteFetch(
      *release, package.directory, stop_source_.get_token());
  if (!CheckPrerequisites(package.directory, &*inventory, fetch) ||
      !InstallNative(package.directory, *inventory))
    return 1;
  state_machine_.TransitionTo(UpdateState::kCompleted);
  return 0;
}

} // namespace kr::updater
