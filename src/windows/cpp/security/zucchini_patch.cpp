#include "krypton/updater/windows/zucchini_patch.hpp"

#include "krypton/updater/windows/release_security.hpp"
#include "krypton/updater/windows/resource_ids.h"

#include <windows.h>

#include <array>
#include <format>
#include <fstream>
#include <utility>

namespace kr::updater::windows {

ZucchiniPatchHelper::ZucchiniPatchHelper(TemporaryInstallDirectory workspace,
                                         std::filesystem::path executable,
                                         ScopedFileHandle lock)
    : workspace_(std::move(workspace)), executable_(std::move(executable)),
      lock_(std::move(lock)) {}

std::expected<ZucchiniPatchHelper, std::string> ZucchiniPatchHelper::Create() {
  const auto resource =
      FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_ZUCCHINI_HELPER), RT_RCDATA);
  const auto loaded = resource ? LoadResource(nullptr, resource) : nullptr;
  const auto bytes = loaded ? LockResource(loaded) : nullptr;
  const auto size = resource ? SizeofResource(nullptr, resource) : 0;
  if (!bytes || !size)
    return std::unexpected(
        "The updater is missing its embedded Zucchini helper.");
  auto workspace = TemporaryInstallDirectory::Create();
  if (!workspace)
    return std::unexpected(workspace.error());
  auto executable = workspace->path() / "KryptonPatch.exe";
  {
    std::ofstream file(executable, std::ios::binary | std::ios::trunc);
    file.write(static_cast<const char *>(bytes),
               static_cast<std::streamsize>(size));
    file.close();
    if (!file)
      return std::unexpected("Could not extract the Zucchini helper.");
  }
  auto lock = LockFileForVerification(executable);
  if (!lock)
    return std::unexpected("Could not lock the extracted Zucchini helper.");
  const auto hash = Sha256File(executable);
  if (!hash || *hash != KR_ZUCCHINI_SHA256)
    return std::unexpected(
        "The extracted Zucchini helper failed its embedded hash check.");
  return ZucchiniPatchHelper(std::move(*workspace), std::move(executable),
                             std::move(lock));
}

std::expected<void, std::string> ZucchiniPatchHelper::Apply(
    const std::filesystem::path &base, const std::filesystem::path &patch,
    const std::filesystem::path &output, std::uint64_t expected_size,
    DWORD timeout_ms) const {
  constexpr std::uint64_t kMaxSize = 2ull * 1024 * 1024 * 1024;
  std::error_code error;
  const auto patch_size = std::filesystem::file_size(patch, error);
  if (!expected_size || expected_size > kMaxSize || error ||
      patch_size > kMaxSize)
    return std::unexpected("Invalid Zucchini patch size.");
  std::array<std::uint32_t, 6> header{};
  std::ifstream stream(patch, std::ios::binary);
  if (!stream.read(reinterpret_cast<char *>(header.data()), sizeof(header)) ||
      header[0] != 0x6363755a || header[4] != expected_size ||
      header[2] != std::filesystem::file_size(base, error) || error)
    return std::unexpected(
        "The Zucchini patch does not match its signed input/output sizes.");
  stream.close();
  auto command =
      std::format(L"\"{}\" -apply \"{}\" \"{}\" \"{}\"", executable_.wstring(),
                  base.wstring(), patch.wstring(), output.wstring());
  STARTUPINFOW startup{sizeof(STARTUPINFOW)};
  PROCESS_INFORMATION child{};
  if (!CreateProcessW(executable_.c_str(), command.data(), nullptr, nullptr,
                      FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                      nullptr, workspace_.path().c_str(), &startup, &child))
    return std::unexpected("Could not start the Zucchini patch helper.");
  const ScopedFileHandle process(child.hProcess);
  const ScopedFileHandle thread(child.hThread);
  const auto wait = WaitForSingleObject(process.get(), timeout_ms);
  if (wait != WAIT_OBJECT_0) {
    if (TerminateProcess(process.get(), ERROR_TIMEOUT))
      WaitForSingleObject(process.get(), INFINITE);
    return std::unexpected("Zucchini did not finish within the patch timeout.");
  }
  DWORD exit_code{};
  if (!GetExitCodeProcess(process.get(), &exit_code) || exit_code != 0 ||
      std::filesystem::file_size(output, error) != expected_size || error)
    return std::unexpected(
        "Zucchini could not reconstruct the signed package.");
  return {};
}

} // namespace kr::updater::windows
