#include "krypton/updater/windows/install_cleanup.hpp"
#include "krypton/updater/windows/canonical_payload.hpp"
#include "krypton/updater/windows/content_update.hpp"
#include "krypton/updater/windows/update_floor.hpp"

#include "krypton/updater/release_manifest.hpp"
#include "krypton/updater/windows/chromium_install.hpp"
#include "krypton/updater/windows/release_security.hpp"
#include "krypton/updater/windows/version_manager.hpp"

// clang-format off
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
// clang-format on

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <utility>
#include <vector>

namespace kr::updater::windows {
namespace {
namespace fs = std::filesystem;

ScopedFileHandle LockPlainDirectory(const fs::path &path) {
  ScopedFileHandle directory(CreateFileW(
      path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  FILE_ATTRIBUTE_TAG_INFO attributes{};
  if (directory.get() == INVALID_HANDLE_VALUE ||
      !GetFileInformationByHandleEx(directory.get(), FileAttributeTagInfo,
                                    &attributes, sizeof(attributes)) ||
      (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
      !(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY))
    return {};
  return directory;
}

std::unique_ptr<void, decltype(&LocalFree)> PrivateDirectoryAcl() {
  const auto token = GetCurrentProcessToken();
  DWORD bytes = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
  if (!bytes)
    return {nullptr, LocalFree};
  std::vector<std::byte> user(bytes);
  if (!GetTokenInformation(token, TokenUser, user.data(), bytes, &bytes))
    return {nullptr, LocalFree};

  LPWSTR sid = nullptr;
  if (!ConvertSidToStringSidW(
          reinterpret_cast<const TOKEN_USER *>(user.data())->User.Sid, &sid))
    return {nullptr, LocalFree};
  const std::unique_ptr<wchar_t, decltype(&LocalFree)> sid_owner(sid,
                                                                 LocalFree);
  const std::wstring acl = std::wstring(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;") +
                           sid_owner.get() + L")";
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
    return {nullptr, LocalFree};
  return {descriptor, LocalFree};
}
bool Digest(std::wstring_view name) {
  return name.size() == 64 && std::ranges::all_of(name, [](wchar_t ch) {
           return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
         });
}
bool Stale(const fs::directory_entry &entry) {
  std::error_code error;
  const auto written = entry.last_write_time(error);
  return !error &&
         fs::file_time_type::clock::now() - written > std::chrono::hours(24);
}
template <typename Callback>
void Children(const fs::path &root, Callback &&callback) {
  if (!VersionManager::IsPlainDirectory(root))
    return;
  std::error_code error;
  for (auto entry = fs::directory_iterator(root, error);
       !error && entry != fs::directory_iterator{}; entry.increment(error))
    callback(*entry);
}
bool SamePath(const fs::path &left, const fs::path &right) {
  return _wcsicmp(left.lexically_normal().c_str(),
                  right.lexically_normal().c_str()) == 0;
}
std::string CurrentPackage(const fs::path &cache, std::string_view version) {
  const auto bytes =
      ReadBoundedFile(cache / "accepted.signed", 16 * 1024 * 1024 + 64);
  if (!bytes || bytes->size() <= 64)
    return {};
  const std::string_view signature(bytes->data(), 64);
  const std::string_view metadata(bytes->data() + 64, bytes->size() - 64);
  if (!VerifyReleaseSignature(metadata, signature))
    return {};
  const auto now = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  const auto release = ParseAnySignedRelease(metadata, now, true);
  return release && release->version == version ? release->full.sha256
                                                : std::string{};
}
void CleanupUnusedLegacyPackages(const fs::path &cache,
                                 std::string_view installed_hash) {
  std::error_code error;
  if (fs::exists(cache / "pending.signed", error) || error)
    return;
  const std::wstring installed(installed_hash.begin(), installed_hash.end());
  const auto packages = cache / "packages";
  std::vector<fs::path> remove;
  Children(packages, [&](const fs::directory_entry &entry) {
    const auto name = entry.path().filename().wstring();
    if (name.size() <= 64 || !Digest(std::wstring_view(name).substr(0, 64)))
      return;
    const std::wstring_view suffix(name.data() + 64, name.size() - 64);
    const auto identity = name.substr(0, 64);
    std::error_code lookup;
    const auto worker_artifact =
        suffix == L".7z.manifest.json" || suffix == L".7z.manifest.json.sig" ||
        suffix == L".delta" || suffix == L".delta.part" ||
        (fs::exists(packages / (identity + L".7z.manifest.json"), lookup) &&
         !lookup);
    if ((suffix == L".7z" || suffix == L".7z.manifest.json" ||
         suffix == L".7z.manifest.json.sig" || suffix == L".delta" ||
         suffix == L".7z.part" || suffix == L".delta.part") &&
        (identity == installed || worker_artifact || Stale(entry)))
      remove.push_back(entry.path());
  });
  for (const auto &path : remove)
    (void)VersionManager::RemoveOwnedFile(packages, path);
}

void CleanupPackages(const fs::path &cache,
                     std::string_view installed_package) {
  std::error_code error;
  if (installed_package.size() != 64 ||
      fs::exists(cache / "pending.signed", error) || error)
    return;
  const std::wstring current(installed_package.begin(),
                             installed_package.end());
  if (!Digest(current))
    return;
  const auto packages = cache / "packages";
  std::vector<std::pair<fs::file_time_type, std::wstring>> previous;
  Children(packages, [&](const fs::directory_entry &entry) {
    const auto name = entry.path().filename().wstring();
    if (name.size() != 67 || !name.ends_with(L".7z") ||
        !Digest(std::wstring_view(name).substr(0, 64)) ||
        name.substr(0, 64) == current)
      return;
    const auto written = entry.last_write_time(error);
    if (!error)
      previous.emplace_back(written, name.substr(0, 64));
  });
  std::ranges::sort(
      previous, [](const auto &a, const auto &b) { return a.first > b.first; });
  const auto base = previous.empty() ? std::wstring{} : previous.front().second;
  Children(packages, [&](const fs::directory_entry &entry) {
    const auto name = entry.path().filename().wstring();
    if (name.size() <= 64 || !Digest(std::wstring_view(name).substr(0, 64)))
      return;
    const auto hash = name.substr(0, 64);
    const auto suffix = std::wstring_view(name).substr(64);
    const bool package = suffix == L".7z" || suffix == L".7z.manifest.json" ||
                         suffix == L".7z.manifest.json.sig";
    const bool partial = suffix == L".7z.part" || suffix == L".delta.part";
    if ((package && hash != current && hash != base) || suffix == L".delta" ||
        (partial && Stale(entry)))
      (void)VersionManager::RemoveOwnedFile(packages, entry.path());
  });
}
void CleanupPartialDownloads(const fs::path &cache) {
  const auto packages = cache / "packages";
  Children(packages, [&](const fs::directory_entry &entry) {
    const auto name = entry.path().filename().wstring();
    if (!name.ends_with(L".download.part") || name.size() != 78 ||
        !Digest(std::wstring_view(name).substr(0, 64)) || !Stale(entry))
      return;
    const auto lock_path = packages / (name.substr(0, 64) + L".download.lock");
    const auto lock = OpenUpdateLock(lock_path, false);
    if (lock && Stale(entry))
      (void)VersionManager::RemoveOwnedFile(packages, entry.path());
  });
}

void CleanupWorkers(const fs::path &cache,
                    const ChromiumInstallation &installed) {
  std::array<wchar_t, 32768> own{};
  const auto length =
      GetModuleFileNameW(nullptr, own.data(), static_cast<DWORD>(own.size()));
  if (!length || length >= own.size())
    return;
  const auto running = fs::path(own.data()).parent_path();
  const auto helper = installed.application / installed.version /
                      "Installer/KryptonUpdater.exe";
  const auto installed_hash = Sha256File(helper);
  if (!installed_hash)
    return;
  const std::wstring keep(installed_hash->begin(), installed_hash->end());
  const auto workers = cache / "workers";
  Children(workers, [&](const fs::directory_entry &entry) {
    const auto name = entry.path().filename().wstring();
    if (!Digest(name) || name == keep || SamePath(entry.path(), running) ||
        !VersionManager::IsPlainDirectory(entry.path()))
      return;
    bool owned = true;
    Children(entry.path(), [&](const fs::directory_entry &child) {
      const auto file = child.path().filename().native();
      owned &=
          file == L"KryptonUpdater.exe" || file == L"KryptonUpdater.exe.sig";
    });
    if (owned)
      (void)VersionManager::RemoveOwnedDirectory(workers, entry.path());
  });
}
void CleanupWorkspaces(const fs::path &parent) {
  Children(parent, [&](const fs::directory_entry &entry) {
    const auto name = entry.path().filename().wstring();
    GUID identifier{};
    if (name.starts_with(L"KryptonSetup-") && name.size() == 51 &&
        SUCCEEDED(CLSIDFromString(name.c_str() + 13, &identifier)) &&
        Stale(entry))
      (void)VersionManager::RemoveOwnedDirectory(parent, entry.path());
  });
}

void CleanupPendingPayloads(const fs::path &cache) {
  std::string pending_identity;
  std::error_code error;
  const auto pending = cache / "pending.signed";
  if (fs::exists(pending, error)) {
    const auto envelope = ReadBoundedFile(pending, 16 * 1024 * 1024 + 64);
    if (!envelope || envelope->size() <= 64)
      return;
    const auto proof = std::string_view(*envelope).substr(0, 64);
    const auto bytes = std::string_view(*envelope).substr(64);
    if (!VerifyReleaseSignature(bytes, proof))
      return;
    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    const auto release = ParseAnySignedRelease(bytes, now, true);
    if (!release)
      return;
    if (release->schema == 2 && release->expires > now)
      pending_identity = ManifestIdentity(release->package_manifest);
  } else if (error) {
    return;
  }
  const auto root = cache / "pending-payload";
  const std::wstring keep(pending_identity.begin(), pending_identity.end());
  Children(root, [&](const fs::directory_entry &entry) {
    const auto name = entry.path().filename().wstring();
    if (name != keep && Digest(name) && Stale(entry))
      (void)VersionManager::RemoveOwnedDirectory(root, entry.path());
  });
}

void CleanupStaging(const fs::path &application) {
  Children(application, [&](const fs::directory_entry &entry) {
    const auto name = entry.path().filename().u8string();
    if (name.size() >= 12 && name.starts_with(u8"app-") &&
        name.ends_with(u8".staging") &&
        SemVer::Parse({reinterpret_cast<const char *>(name.data() + 4),
                       name.size() - 12}) &&
        Stale(entry))
      (void)VersionManager::RemoveOwnedDirectory(application, entry.path());
  });
}
} // namespace

TemporaryInstallDirectory::TemporaryInstallDirectory(
    fs::path path, ScopedFileHandle directory_lock)
    : path_(std::move(path)), directory_lock_(std::move(directory_lock)) {}
TemporaryInstallDirectory::TemporaryInstallDirectory(
    TemporaryInstallDirectory &&other) noexcept
    : path_(std::exchange(other.path_, {})),
      directory_lock_(std::move(other.directory_lock_)) {}
TemporaryInstallDirectory::~TemporaryInstallDirectory() {
  directory_lock_.reset();
  try {
    if (!path_.empty())
      (void)VersionManager::RemoveOwnedDirectory(path_.parent_path(), path_);
  } catch (...) {
  }
}
std::expected<TemporaryInstallDirectory, std::string>
TemporaryInstallDirectory::Create() {
  std::array<wchar_t, 32768> temporary{};
  const auto length =
      GetTempPathW(static_cast<DWORD>(temporary.size()), temporary.data());
  if (!length || length >= temporary.size())
    return std::unexpected("Could not find the installer temporary directory.");
  auto parent = fs::path(temporary.data()).lexically_normal();
  if (!parent.has_filename() && parent != parent.root_path())
    parent = parent.parent_path();
  return CreateIn(parent);
}

std::expected<TemporaryInstallDirectory, std::string>
TemporaryInstallDirectory::CreateIn(const fs::path &parent) {
  const auto parent_lock = LockPlainDirectory(parent);
  if (!parent_lock || !VersionManager::IsPlainDirectory(parent))
    return std::unexpected(
        "The installer temporary directory is not a regular directory.");
  CleanupWorkspaces(parent);
  GUID identifier{};
  std::array<wchar_t, 39> name{};
  if (FAILED(CoCreateGuid(&identifier)) ||
      !StringFromGUID2(identifier, name.data(), static_cast<int>(name.size())))
    return std::unexpected(
        "Could not create an installer workspace identifier.");
  const auto directory =
      parent / (std::wstring(L"KryptonSetup-") + name.data());
  const auto descriptor = PrivateDirectoryAcl();
  if (!descriptor)
    return std::unexpected("Could not secure the installer workspace.");
  SECURITY_ATTRIBUTES security{sizeof(security), descriptor.get(), FALSE};
  if (!CreateDirectoryW(directory.c_str(), &security))
    return std::unexpected("Could not create the installer workspace.");
  auto lock = LockPlainDirectory(directory);
  if (!lock || !VersionManager::IsPlainDirectory(directory))
    return std::unexpected("Could not verify the installer workspace.");
  return TemporaryInstallDirectory(directory, std::move(lock));
}
void CleanupInstallArtifacts(const fs::path &application,
                             std::string_view installed_package) noexcept {
  try {
    const auto installed = FindChromiumInstallation();
    if (!installed || !SamePath(installed->application, application) ||
        !VersionManager::IsPlainDirectory(application))
      return;
    CleanupStaging(application);
    const auto cache = application.parent_path() / "Update";
    if (!VersionManager::IsPlainDirectory(cache))
      return;
    CleanupWorkspaces(cache);
    CleanupPendingPayloads(cache);
    CleanupPartialDownloads(cache);
    if (installed_package.empty())
      CleanupUnusedLegacyPackages(cache,
                                  CurrentPackage(cache, installed->version));
    else
      CleanupPackages(cache, installed_package);
    CleanupWorkers(cache, *installed);
  } catch (...) {
    // Best-effort cleanup must not turn a confirmed install into a failure.
  }
}
} // namespace kr::updater::windows
