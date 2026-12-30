#include "krypton/updater/windows/signed_update_service.hpp"

#include "krypton/updater/build_target.hpp"
#include "krypton/updater/content_release.hpp"
#include "krypton/updater/windows/canonical_payload.hpp"
#include "krypton/updater/windows/content_update.hpp"
#include "krypton/updater/release_manifest.hpp"
#include "krypton/updater/updater_engine.hpp"
#include "krypton/updater/windows/browser_files.hpp"
#include "krypton/updater/windows/chromium_install.hpp"
#include "krypton/updater/windows/http_downloader.hpp"
#include "krypton/updater/windows/install_cleanup.hpp"
#include "krypton/updater/windows/release_security.hpp"
#include "krypton/updater/windows/release_trust.hpp"
#include "krypton/updater/windows/version_manager.hpp"
// clang-format off
#include <windows.h>
#include <tlhelp32.h>
#include <RestartManager.h>
#include <netlistmgr.h>
#include <Poco/JSON/Object.h>
// clang-format on
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>

namespace kr::updater::windows {
namespace {
namespace fs = std::filesystem;

bool IsMeteredConnection() {
  const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE)
    return false;
  const bool metered = [] {
    INetworkCostManager *cost_manager = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(NetworkListManager), nullptr,
                                CLSCTX_ALL, IID_PPV_ARGS(&cost_manager))))
      return false;
    const auto release = [](INetworkCostManager *manager) {
      manager->Release();
    };
    const std::unique_ptr<INetworkCostManager, decltype(release)> manager(
        cost_manager, release);
    DWORD cost = NLM_CONNECTION_COST_UNKNOWN;
    return SUCCEEDED(manager->GetCost(&cost, nullptr)) &&
           cost != NLM_CONNECTION_COST_UNKNOWN &&
           (cost & NLM_CONNECTION_COST_UNRESTRICTED) == 0;
  }();
  if (SUCCEEDED(apartment))
    CoUninitialize();
  return metered;
}

class ScopedDownloadEcoQoS {
public:
  explicit ScopedDownloadEcoQoS(bool enable) noexcept {
    if (!enable)
      return;
    PROCESS_POWER_THROTTLING_STATE state{
        PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
        PROCESS_POWER_THROTTLING_EXECUTION_SPEED};
    enabled_ =
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
                              &state, sizeof(state)) != FALSE;
  }

  ScopedDownloadEcoQoS(const ScopedDownloadEcoQoS &) = delete;
  ScopedDownloadEcoQoS &operator=(const ScopedDownloadEcoQoS &) = delete;

  ~ScopedDownloadEcoQoS() {
    if (!enabled_)
      return;
    PROCESS_POWER_THROTTLING_STATE state{
        PROCESS_POWER_THROTTLING_CURRENT_VERSION, 0, 0};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state,
                          sizeof(state));
  }

private:
  bool enabled_ = false;
};

fs::path Suffixed(fs::path path, const wchar_t *suffix) {
  path += suffix;
  return path;
}
struct HandleCloser {
  void operator()(void *value) const {
    if (value && value != INVALID_HANDLE_VALUE)
      CloseHandle(value);
  }
};
using Handle = std::unique_ptr<void, HandleCloser>;
Handle g_relaunch_event;
std::uint64_t Now() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}
DWORD ReplaceOpenFile(const fs::path &temporary, const fs::path &file) {
  Handle handle(
      CreateFileW(temporary.c_str(), GENERIC_WRITE | DELETE,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (handle.get() == INVALID_HANDLE_VALUE || !FlushFileBuffers(handle.get()))
    return GetLastError();

  std::error_code error;
  const auto destination = fs::absolute(file, error);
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

bool IsBlockedTarget(const fs::path &file, DWORD error) {
  if (error != ERROR_ACCESS_DENIED)
    return false;
  const DWORD attrs = GetFileAttributesW(file.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY));
}

std::expected<void, std::string> Write(const fs::path &file,
                                       std::string_view value) {
  auto temporary = file;
  temporary += ".tmp";
  std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
  stream.write(value.data(), static_cast<std::streamsize>(value.size()));
  stream.close();
  if (stream) {
    DWORD error = ReplaceOpenFile(temporary, file);
    if (error == ERROR_SUCCESS)
      return {};
    if (error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_SUPPORTED ||
        error == ERROR_INVALID_FUNCTION ||
        error == ERROR_CALL_NOT_IMPLEMENTED ||
        error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED) {
      constexpr DWORD retry_delays_ms[] = {0, 25, 50, 75, 100};
      for (const DWORD delay : retry_delays_ms) {
        if (IsBlockedTarget(file, error))
          break;
        if (delay)
          Sleep(delay);
        if (MoveFileExW(temporary.c_str(), file.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
          return {};
        error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED)
          break;
      }
    }
  }
  DeleteFileW(temporary.c_str());
  return std::unexpected("Could not persist verified update metadata.");
}
void Log(const fs::path &cache, std::string_view message) {
  const auto path = cache / "update.log";
  std::error_code error;
  const auto size = fs::file_size(path, error);
  std::ofstream stream(path, std::ios::binary | ((!error && size < 1024 * 1024)
                                                     ? std::ios::app
                                                     : std::ios::trunc));
  stream << Now() << ' ' << message << '\n';
}
void Status(const fs::path &cache, std::string_view state, int progress = 0,
            std::string_view version = {}, std::string_view message = {}) {
  Poco::JSON::Object value;
  value.set("state", std::string(state));
  value.set("progress", progress);
  value.set("version", std::string(version));
  value.set("message", std::string(message));
  value.set("updated", Now());
  std::ostringstream stream;
  value.stringify(stream);
  const auto saved = Write(cache / "status.json", stream.str());
  if (!saved)
    Log(cache, saved.error());
}
void FinishRequestedRelaunch(const fs::path &cache,
                             const fs::path &application) {
  if (!g_relaunch_event ||
      WaitForSingleObject(g_relaunch_event.get(), 0) != WAIT_OBJECT_0)
    return;
  const auto executable = BrowserProgram(application);
  auto command =
      std::format(L"\"{}\" --restore-last-session", executable.wstring());
  STARTUPINFOW startup{sizeof(STARTUPINFOW)};
  PROCESS_INFORMATION child{};
  if (CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr,
                     FALSE, 0, nullptr, application.c_str(), &startup,
                     &child)) {
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    ResetEvent(g_relaunch_event.get());
  } else {
    Log(cache, "Could not reopen Krypton after the requested update relaunch.");
  }
}
struct RequestedRelaunch {
  const fs::path &cache;
  const fs::path &application;
  ~RequestedRelaunch() noexcept {
    try {
      FinishRequestedRelaunch(cache, application);
    } catch (...) {
      // A relaunch failure cannot unwind the update worker.
    }
  }
};

std::expected<SignedRelease, std::string> LoadRelease(const fs::path &metadata,
                                                      bool expired = false) {
  const auto envelope = ReadBoundedFile(metadata, 16 * 1024 * 1024 + 64);
  if (!envelope || envelope->size() <= 64)
    return std::unexpected("Signed release metadata is missing.");
  const std::string_view proof(envelope->data(), 64);
  const std::string_view bytes(envelope->data() + 64, envelope->size() - 64);
  if (!VerifyReleaseSignature(bytes, proof))
    return std::unexpected("Release signature verification failed.");
  return ParseAnySignedRelease(bytes, Now(), expired);
}
std::expected<void, std::string>
RelaunchWorker(const fs::path &cache, const BackgroundUpdateOptions &options) {
  std::array<wchar_t, 32768> name{};
  if (!GetModuleFileNameW(nullptr, name.data(),
                          static_cast<DWORD>(name.size())))
    return std::unexpected("Could not locate the updater.");
  const fs::path current(name.data());
  auto signature = current;
  signature += ".sig";
  if (!VerifyReleaseFile(current, signature))
    return std::unexpected(
        "The updater executable's release signature is invalid.");
  const auto hash = Sha256File(current);
  if (!hash)
    return std::unexpected(hash.error());
  const auto directory = cache / "workers" / *hash;
  std::error_code error;
  fs::create_directories(directory, error);
  if (error)
    return std::unexpected("Could not create the updater worker directory.");
  const auto executable = directory / "KryptonUpdater.exe";
  auto proof = executable;
  proof += ".sig";
  if (!VerifyReleaseFile(executable, proof)) {
    fs::copy_file(current, executable, fs::copy_options::overwrite_existing,
                  error);
    if (error)
      return std::unexpected("Could not stage the updater worker.");
    fs::copy_file(signature, proof, fs::copy_options::overwrite_existing,
                  error);
    if (error || !VerifyReleaseFile(executable, proof))
      return std::unexpected("Could not verify the staged updater worker.");
  }
  auto command =
      std::format(L"\"{}\" --worker --silent{}{}{}", executable.wstring(),
                  options.check_only ? L" --check" : L"",
                  options.download_only ? L" --download-only" : L"",
                  options.apply_pending ? L" --apply-pending" : L"");
  if (options.browser_start)
    command += L" --browser-start";
  if (options.require_delta)
    command += L" --require-delta";
  if (!options.release_file.empty())
    command +=
        std::format(L" --release-file \"{}\"", options.release_file.wstring());
  STARTUPINFOW startup{sizeof(STARTUPINFOW)};
  PROCESS_INFORMATION child{};
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr,
                      FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                      nullptr, directory.c_str(), &startup, &child))
    return std::unexpected("Could not start the background update worker.");
  Handle thread(child.hThread), process(child.hProcess);
  return {};
}
std::expected<std::vector<Handle>, std::string>
BrowserProcesses(const fs::path &application) {
  std::vector<Handle> processes;
  Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
  if (snapshot.get() == INVALID_HANDLE_VALUE)
    return std::unexpected("Could not enumerate browser processes.");
  PROCESSENTRY32W entry{sizeof(PROCESSENTRY32W)};
  if (!Process32FirstW(snapshot.get(), &entry))
    return std::unexpected("Could not read browser processes.");
  auto prefix = application.lexically_normal().wstring();
  if (!prefix.ends_with(L'\\'))
    prefix += L'\\';
  do {
    if (!IsBrowserProcessName(entry.szExeFile))
      continue;
    Handle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                               FALSE, entry.th32ProcessID));
    if (!process) {
      if (GetLastError() == ERROR_ACCESS_DENIED)
        return std::unexpected("A browser process could not be inspected. The "
                               "update remains staged.");
      continue;
    }
    std::array<wchar_t, 32768> image{};
    DWORD length = static_cast<DWORD>(image.size());
    if (!QueryFullProcessImageNameW(process.get(), 0, image.data(), &length)) {
      if (WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0)
        continue;
      return std::unexpected("A browser process path could not be inspected.");
    }
    if (length >= prefix.size() &&
        _wcsnicmp(image.data(), prefix.c_str(), prefix.size()) == 0)
      processes.push_back(std::move(process));
  } while (Process32NextW(snapshot.get(), &entry));
  if (GetLastError() != ERROR_NO_MORE_FILES)
    return std::unexpected("Browser enumeration did not finish.");
  return processes;
}
std::expected<void, std::string> WaitForBrowserExit(const fs::path &application,
                                                    const fs::path &cache) {
  for (;;) {
    auto processes = BrowserProcesses(application);
    if (!processes)
      return std::unexpected(processes.error());
    if (processes->empty())
      return {};
    Log(cache, "Update verified; waiting for browser processes to exit.");
    for (const auto &process : *processes)
      if (WaitForSingleObject(process.get(), INFINITE) != WAIT_OBJECT_0)
        return std::unexpected("Could not wait for the browser to close.");
    // Re-snapshot only after process exit events, including processes created
    // while the download or a previous process was still running.
  }
}
struct LockedExecutable {
  fs::path file;
  DWORD error{};
};
std::optional<LockedExecutable>
FindLockedExecutable(const ChromiumInstallation &installation) {
  std::vector<Handle> files;
  // The program's other names are links to the same file, so opening one of
  // them as well would collide with the handle held here.
  for (const auto &file :
       {BrowserProgram(installation.application),
        BrowserLibrary(installation.application / installation.version)}) {
    const auto opened =
        CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (opened == INVALID_HANDLE_VALUE)
      return LockedExecutable{file, GetLastError()};
    files.emplace_back(opened);
  }
  return std::nullopt;
}
bool ExecutablesUnlocked(const ChromiumInstallation &installation) {
  return !FindLockedExecutable(installation);
}
// Restart Manager names only user-mode processes that still hold the file.
// Kernel-mode opens and handles closed before the query are not reported.
std::string DescribeLockOwners(const fs::path &file) {
  DWORD session{};
  wchar_t key[CCH_RM_SESSION_KEY + 1]{};
  if (RmStartSession(&session, 0, key) != ERROR_SUCCESS)
    return "lock owners unavailable";
  struct Session {
    DWORD value;
    ~Session() { RmEndSession(value); }
  } owner{session};
  LPCWSTR path = file.c_str();
  UINT needed{}, count{};
  DWORD reboot{};
  if (RmRegisterResources(session, 1, &path, 0, nullptr, 0, nullptr) !=
      ERROR_SUCCESS)
    return "lock owners unavailable";
  const auto query = RmGetList(session, &needed, &count, nullptr, &reboot);
  if (query == ERROR_SUCCESS)
    return "no lock owner reported";
  if (query != ERROR_MORE_DATA || !needed || needed > 1024)
    return "lock owners unavailable";
  std::vector<RM_PROCESS_INFO> owners(needed);
  count = needed;
  if (RmGetList(session, &needed, &count, owners.data(), &reboot) !=
      ERROR_SUCCESS)
    return "lock owners changed";
  std::string names;
  for (UINT index = 0; index < count; ++index) {
    const auto &owner_info = owners[index];
    const std::wstring_view service(owner_info.strServiceShortName);
    const std::wstring_view name =
        service.empty() ? std::wstring_view(owner_info.strAppName) : service;
    if (!names.empty())
      names += ", ";
    for (const wchar_t ch : name)
      names.push_back(ch > 31 && ch < 127 ? static_cast<char>(ch) : '?');
    names += std::format(" ({})", owner_info.Process.dwProcessId);
  }
  return "held by " + names;
}
// Security scanners and the shell can open the executables for a moment after
// the browser exits. Re-check for a bounded grace period instead of failing on
// the first sharing violation; a browser that starts again resets the period.
constexpr auto kExecutableLockGrace = std::chrono::seconds(30);
constexpr auto kFirstLockRecheck = std::chrono::milliseconds(50);
constexpr auto kLongestLockRecheck = std::chrono::milliseconds(1000);
std::expected<void, std::string>
WaitForExecutableLocks(const ChromiumInstallation &installed,
                       const fs::path &cache) {
  using Clock = std::chrono::steady_clock;
  for (;;) {
    if (const auto exited = WaitForBrowserExit(installed.application, cache);
        !exited)
      return std::unexpected(exited.error());
    const auto closed = Clock::now();
    auto delay = std::chrono::milliseconds(kFirstLockRecheck);
    bool restarted = false;
    while (!restarted) {
      const auto locked = FindLockedExecutable(installed);
      const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
          Clock::now() - closed);
      if (!locked) {
        if (waited >= kFirstLockRecheck)
          Log(cache, std::format("Browser executable locks cleared {} ms after "
                                 "the browser closed.",
                                 waited.count()));
        return {};
      }
      if (locked->error == ERROR_FILE_NOT_FOUND ||
          locked->error == ERROR_PATH_NOT_FOUND)
        return std::unexpected(
            "The installation changed; the update remains staged.");
      if (waited >= kExecutableLockGrace) {
        Log(cache,
            std::format("{} stayed locked for {} ms after the browser closed "
                        "(error {}; {}).",
                        locked->file.filename().string(), waited.count(),
                        locked->error, DescribeLockOwners(locked->file)));
        return std::unexpected("Browser files remain locked. The update is "
                               "retained for the next startup.");
      }
      Sleep(static_cast<DWORD>(
          std::min(delay, kExecutableLockGrace - waited).count()));
      delay = std::min(delay * 2, kLongestLockRecheck);
      const auto processes = BrowserProcesses(installed.application);
      if (!processes)
        return std::unexpected(processes.error());
      restarted = !processes->empty();
    }
  }
}
struct UpdateObserver final : IUpdaterObserver {
  std::string error;
  void OnStateChanged(UpdateState) override {}
  void OnProgress(const ProgressReport &) override {}
  void OnSecurityAlert(const SecurityAlert &) override {}
  void OnError(std::string_view message) override { error = message; }
};
std::expected<void, std::string>
Download(HttpDownloader &http, const std::string &url, const SignedAsset &asset,
         const fs::path &destination, const fs::path &cache,
         const fs::path &local_source = {}) {
  if (FileMatches(destination, asset.size, asset.sha256))
    return {};
  auto partial = destination;
  partial += ".part";
  if (!local_source.empty()) {
    if (!FileMatches(local_source, asset.size, asset.sha256))
      return std::unexpected(
          "The local asset does not match the signed release.");
    std::error_code error;
    fs::copy_file(local_source, partial, fs::copy_options::overwrite_existing,
                  error);
    if (error || !FileMatches(partial, asset.size, asset.sha256) ||
        !MoveFileExW(partial.c_str(), destination.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
      return std::unexpected("Could not stage the signed local update asset.");
    Log(cache, std::format("Staged signed local asset: {} ({} bytes).",
                           asset.name, asset.size));
    return {};
  }
  int last_percent = -1;
  const auto downloaded = http.DownloadToFile(
      url, partial,
      [&](const DownloadProgress &progress) {
        const auto percent =
            static_cast<int>(progress.bytes_received * 100 / asset.size);
        if (percent != last_percent) {
          last_percent = percent;
          Status(cache, "downloading", percent);
        }
      },
      {}, asset.size);
  if (!downloaded)
    Log(cache, DescribeHttpFailure(downloaded.error()));
  if (!downloaded || downloaded->bytes_downloaded != asset.size ||
      downloaded->sha256_hex != asset.sha256) {
    std::error_code ignored;
    fs::remove(partial, ignored);
    return std::unexpected(
        "The update download failed its signed size or SHA-256 check.");
  }
  if (!MoveFileExW(partial.c_str(), destination.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    return std::unexpected("Could not commit the verified download.");
  return {};
}
std::expected<std::string, std::string>
RunWorker(const BackgroundUpdateOptions &options,
          ChromiumInstallation installed, const fs::path &cache) {
  Handle lock(CreateFileW((cache / "worker.lock").c_str(),
                          GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr));
  if (lock.get() == INVALID_HANDLE_VALUE)
    return "An update worker is already running.";
  const auto pending_path = cache / "pending.signed";
  std::error_code pending_error;
  if (fs::exists(pending_path, pending_error) && !pending_error) {
    const auto staged = LoadRelease(pending_path, true);
    const auto current = ParseBrowserVersion(installed.version);
    if (staged && current) {
      const auto next = ParseBrowserVersion(staged->version);
      if (next && *next <= *current && fs::remove(pending_path, pending_error) && !pending_error)
        ClearObsoleteContentUpdate(cache, *staged);
    }
  }
  CleanupInstallArtifacts(installed.application);
  g_relaunch_event.reset(CreateEventW(nullptr, TRUE, FALSE,
                                      L"Local\\KryptonSignedUpdateRelaunch"));
  if (!g_relaunch_event)
    return std::unexpected("Could not create the update relaunch event.");
  ResetEvent(g_relaunch_event.get());
  Status(cache, "checking");
  const auto packages = cache / "packages";
  std::error_code error;
  fs::create_directories(packages, error);
  if (error)
    return std::unexpected("Could not create the update package cache.");
  HttpDownloader http;
  auto pending = cache / "pending.signed";
  if (!options.apply_pending) {
    const bool automatic_download =
        options.browser_start && options.release_file.empty();
    if (automatic_download && IsMeteredConnection()) {
      constexpr auto message =
          "Automatic update deferred on a metered connection.";
      Status(cache, "deferred", 0, {}, message);
      return message;
    }
    const ScopedDownloadEcoQoS eco_qos(automatic_download);
    const auto endpoint =
        std::format("https://github.com/{}/releases/latest/"
                    "download/{}",
                    kReleaseRepository, kContentReleaseMetadata);
    auto bytes = std::expected<std::string, HttpFailure>(
        std::unexpected(HttpError::kNotFound));
    bool resumed_pending = false;
    auto proof = std::expected<std::string, HttpFailure>(
        std::unexpected(HttpError::kNotFound));
    if (options.release_file.empty()) {
      bytes = http.GetString(endpoint);
      proof = http.GetString(endpoint + ".sig");
    } else {
      const auto metadata =
          ReadBoundedFile(options.release_file, 16 * 1024 * 1024);
      const auto signature =
          ReadBoundedFile(Suffixed(options.release_file, L".sig"), 64);
      if (!metadata || !signature)
        return std::unexpected(
            "The signed local release metadata is missing or oversized.");
      bytes = *metadata;
      proof = *signature;
    }
    if (!bytes || !proof) {
      Log(cache,
          std::format("Release metadata fetch: {}; signature fetch: {}",
                      bytes ? "OK" : DescribeHttpFailure(bytes.error()),
                      proof ? "OK" : DescribeHttpFailure(proof.error())));
      std::error_code pending_lookup;
      const bool has_pending = fs::exists(pending, pending_lookup);
      if (pending_lookup)
        return std::unexpected("Could not inspect the staged update state.");
      if (!options.check_only && has_pending) {
        Log(cache, "GitHub is unavailable; resuming the previously signed "
                   "pending update.");
        const auto envelope = ReadBoundedFile(pending, 16 * 1024 * 1024 + 64);
        if (!envelope || envelope->size() <= 64)
          return std::unexpected("The pending update metadata is invalid.");
        resumed_pending = true;
        bytes = envelope->substr(64);
        proof = envelope->substr(0, 64);
      } else if (!bytes && !proof &&
                 bytes.error().kind == HttpError::kNotFound &&
                 proof.error().kind == HttpError::kNotFound) {
        const auto repository_api =
            std::format("https://api.github.com/repos/{}", kReleaseRepository);
        const auto latest = http.GetString(repository_api + "/releases/latest");
        if (!latest)
          Log(cache, std::format("Latest stable release lookup: {}",
                                 DescribeHttpFailure(latest.error())));
        // A missing stable release is normal for a prerelease-only repository.
        // Confirm the repository exists; missing assets in an existing stable
        // release, authorization failures, and network failures remain errors.
        if (!latest && latest.error().kind == HttpError::kNotFound &&
            http.GetString(repository_api).has_value()) {
          Status(cache, "up_to_date", 100, installed.version);
          return "No stable Krypton update is available. Testing prereleases "
                 "can be installed manually.";
        }
        return std::unexpected("Could not fetch signed GitHub release "
                               "metadata. No changes were made.");
      } else {
        return std::unexpected("Could not fetch signed GitHub release "
                               "metadata. No changes were made.");
      }
    }
    if (!VerifyReleaseSignature(*bytes, *proof))
      return std::unexpected("GitHub release signature verification failed.");
    const auto release = ParseAnySignedRelease(*bytes, Now());
    if (!release)
      return std::unexpected(release.error());
    if (release->schema != 2 && !resumed_pending && options.release_file.empty())
      return std::unexpected("Expected versioned release metadata.");
    const auto current = ParseBrowserVersion(installed.version);
    const auto next = ParseBrowserVersion(release->version);
    if (!current || !next)
      return std::unexpected(
          "Could not compare installed and published browser versions.");
    const auto accepted = cache / "accepted.signed";
    std::error_code checkpoint_error;
    const bool has_checkpoint = fs::exists(accepted, checkpoint_error);
    if (checkpoint_error)
      return std::unexpected("The stored release checkpoint could not be inspected.");
    if (has_checkpoint) {
      const auto highest = LoadRelease(accepted, true);
      const auto previous = ReadBoundedFile(accepted, 16 * 1024 * 1024 + 64);
      if (!highest || !previous)
        return std::unexpected(
            "The stored release checkpoint could not be verified.");
      const auto high_version = ParseBrowserVersion(highest->version);
      if (!high_version || release->schema < highest->schema ||
          release->sequence < highest->sequence ||
          *next < *high_version ||
          (release->sequence == highest->sequence &&
           *bytes != std::string_view(*previous).substr(64)))
        return std::unexpected(
            "Release rollback or conflicting metadata was rejected.");
    }
    if (*next <= *current) {
      Status(cache, "up_to_date", 100, installed.version);
      return "Krypton is up to date; no downgrade was attempted.";
    }
    if (options.check_only) {
      Status(cache, "available", 0, release->version);
      return "A verified Krypton update is available: " + release->version;
    }
    const auto archive = packages / (release->full.sha256 + ".7z");
    const auto asset_url = [&](const SignedAsset &asset) {
      return std::format("https://github.com/{}/releases/download/{}/{}",
                         kReleaseRepository, release->tag, asset.name);
    };
    const auto local_asset = [&](const SignedAsset &asset) {
      return options.release_file.empty()
                 ? fs::path{}
                 : options.release_file.parent_path() / asset.name;
    };
    if (release->schema == 2) {
      const auto staged = StageSignedContent(
          *bytes, installed.version, installed.application, cache, options.require_delta, Now(),
          [&](const SignedAsset &asset, const fs::path &destination) {
            return Download(http, asset_url(asset), asset, destination, cache,
                            local_asset(asset));
          },
          [&](std::string_view message) { Log(cache, message); });
      if (!staged)
        return std::unexpected(staged.error());
    } else {
      bool ready = !options.require_delta &&
                   FileMatches(archive, release->full.size, release->full.sha256);
      if (!ready) {
        for (const auto &delta : release->deltas) {
          if (delta.base_version != installed.version)
            continue;
          const auto base = packages / (delta.base_sha256 + ".7z");
          const auto base_hash = Sha256File(base);
          if (!base_hash || *base_hash != delta.base_sha256)
            continue;
          const auto patch = packages / (delta.asset.sha256 + ".delta");
          const auto downloaded =
              Download(http, asset_url(delta.asset), delta.asset, patch, cache,
                       local_asset(delta.asset));
          if (!downloaded) {
            Log(cache, downloaded.error());
            continue;
          }
          auto reconstructed = archive;
          reconstructed += ".part";
          const auto applied = ApplyReleaseDelta(
              base, patch, reconstructed, release->full.size, delta.algorithm);
          if (applied &&
              FileMatches(reconstructed, release->full.size,
                          release->full.sha256) &&
              MoveFileExW(reconstructed.c_str(), archive.c_str(),
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            ready = true;
            Log(cache, std::format("Verified {} delta reconstruction completed: "
                                   "{} bytes; full package {} bytes.",
                                   delta.algorithm, delta.asset.size,
                                   release->full.size));
            break;
          }
          fs::remove(reconstructed, error);
          Log(cache, "Delta could not be used; falling back to the full signed "
                     "package.");
        }
      }
      if (!ready) {
        if (options.require_delta)
          return std::unexpected("No matching signed delta could be applied; "
                                 "full-package fallback is disabled.");
        const auto downloaded =
            Download(http, asset_url(release->full), release->full, archive,
                     cache, local_asset(release->full));
        if (!downloaded)
          return std::unexpected(downloaded.error());
        Log(cache, "Full signed update package downloaded and verified.");
      }
    }
    // Publish checkpoint and pending files only after authenticating the entire
    // package. Interrupted writes fail closed on the next startup.
    const auto envelope = *proof + *bytes;
    for (const auto &path : {accepted, pending}) {
      if (const auto saved = Write(path, envelope); !saved)
        return std::unexpected(saved.error());
    }
  }
  auto release = LoadRelease(pending);
  if (!release)
    return std::unexpected(release.error());
  if (options.download_only) {
    // Standalone setup can finish while the worker is downloading a release.
    const auto latest_install = FindChromiumInstallation();
    if (!latest_install || latest_install->application != installed.application)
      return std::unexpected(
          "The installation changed; the update remains staged.");
    const auto latest_version = ParseBrowserVersion(latest_install->version);
    const auto staged_version = ParseBrowserVersion(release->version);
    if (latest_version && staged_version &&
        *staged_version <= *latest_version &&
        !HasWaitingProgram(latest_install->application, error) &&
        !error) {
      if (fs::remove(pending, error) && !error)
        ClearObsoleteContentUpdate(cache, *release);
      Status(cache, "up_to_date", 100, latest_install->version);
      return "The staged update is already installed.";
    }
  }
  Status(cache, "ready", 100, release->version,
         "The verified update will install when Krypton closes.");
  if (options.download_only)
    return "The signed update is downloaded and staged: " + release->version;
  if (const auto waited = WaitForExecutableLocks(installed, cache); !waited) {
    // The update stays staged; still reopen a browser the user relaunched.
    FinishRequestedRelaunch(cache, installed.application);
    return std::unexpected(waited.error());
  }
  const RequestedRelaunch relaunch{cache, installed.application};
  // Registration may have changed while waiting for a different installer.
  const auto current_install = FindChromiumInstallation();
  if (!current_install || current_install->application != installed.application)
    return std::unexpected(
        "The installation changed; the update remains staged.");
  const auto current = ParseBrowserVersion(current_install->version);
  const auto next = ParseBrowserVersion(release->version);
  if (!current || !next)
    return std::unexpected(
        "Could not compare the staged and installed versions.");
  if (*next <= *current) {
    if (fs::remove(pending, error) && !error)
      ClearObsoleteContentUpdate(cache, *release);
    CleanupInstallArtifacts(current_install->application);
    Status(cache, "up_to_date", 100, current_install->version);
    return "The staged update is no longer newer than the installed browser.";
  }
  // Revalidate freshness and identity after waiting for the browser to close.
  const auto refreshed = LoadRelease(pending);
  if (!refreshed)
    return std::unexpected(refreshed.error());
  if (refreshed->version != release->version ||
      refreshed->sequence != release->sequence ||
      refreshed->schema != release->schema ||
      refreshed->package_manifest != release->package_manifest ||
      refreshed->full.sha256 != release->full.sha256)
    return std::unexpected(
        "The pending release changed while waiting to apply it.");
  release = refreshed;
  if (!ExecutablesUnlocked(*current_install)) {
    return std::unexpected("Browser files are still locked. The update remains "
                           "staged for the next startup.");
  }
  EngineOptions engine_options;
  if (release->schema == 2) {
    const auto ready = EnsurePreparedContent(
        *release, current_install->version, current_install->application,
        cache, pending, options.require_delta,
        Now(),
        [&](const SignedAsset &asset, const fs::path &destination) {
          const auto url = std::format("https://github.com/{}/releases/download/{}/{}",
              kReleaseRepository, release->tag, asset.name);
          const auto local = options.release_file.empty() ? fs::path{} :
              options.release_file.parent_path() / asset.name;
          return Download(http, url, asset, destination, cache, local);
        },
        [&](std::string_view message) { Log(cache, message); });
    if (!ready)
      return std::unexpected(ready.error());
    engine_options.prepared_update = std::move(*ready);
  } else {
    const auto archive = packages / (release->full.sha256 + ".7z");
    if (!FileMatches(archive, release->full.size, release->full.sha256))
      return std::unexpected("The staged update no longer matches its signed hash.");
    if (const auto saved = WriteInstallManifest(archive, *release); !saved)
      return std::unexpected(saved.error());
    engine_options.custom_package_path = archive;
  }
  engine_options.install_root = current_install->application;
  engine_options.silent = true;
  UpdateObserver observer;
  UpdaterEngine engine(engine_options, &observer);
  Status(cache, "installing", 100, release->version);
  Log(cache, "Browser processes exited and executable locks cleared; applying "
             "verified update.");
  if (engine.Execute() != 0) {
    return std::unexpected("Update installation failed: " + observer.error);
  }
  const auto verified = FindChromiumInstallation();
  if (!verified || verified->version != release->version)
    return std::unexpected("Installed version verification failed.");
  fs::remove(pending, error);
  if (release->schema == 2) {
    if (!error)
      ClearCompletedContentUpdate(cache);
    CleanupInstallArtifacts(verified->application);
  } else {
    CleanupInstallArtifacts(verified->application, release->full.sha256);
  }
  Status(cache, "updated", 100, release->version);
  return "Krypton was updated to " + release->version + ".";
}
} // namespace
std::expected<SignedRelease, std::string>
FetchInstallRelease(std::stop_token stop) {
  HttpDownloader http;
  const auto endpoint =
      std::format("https://github.com/{}/releases/latest/"
                  "download/{}",
                  kReleaseRepository, kContentReleaseMetadata);
  const auto bytes = http.GetString(endpoint, stop);
  if (!bytes)
    return std::unexpected(
        std::format("Could not fetch the stable release: {}.",
                    HttpErrorToString(bytes.error().kind)));
  const auto proof = http.GetString(endpoint + ".sig", stop);
  if (!proof || !VerifyReleaseSignature(*bytes, *proof))
    return std::unexpected(
        "The stable release signature could not be verified.");
  auto content = ParseVerifiedContentRelease(*bytes, Now());
  if (!content)
    return std::unexpected(content.error());
  auto release = std::move(content->transport);
  if (const auto installed = FindChromiumInstallation()) {
    const auto checkpoint =
        installed->application.parent_path() / "Update/accepted.signed";
    std::error_code error;
    if (fs::exists(checkpoint, error)) {
      const auto highest = LoadRelease(checkpoint, true);
      const auto previous = ReadBoundedFile(checkpoint, 16 * 1024 * 1024 + 64);
      if (!highest || !previous)
        return std::unexpected(
            "The stored release checkpoint could not be verified.");
      const auto next_version = ParseBrowserVersion(release.version);
      const auto high_version = ParseBrowserVersion(highest->version);
      if (!next_version || !high_version || release.schema < highest->schema ||
          release.sequence < highest->sequence ||
          *next_version < *high_version ||
          (release.sequence == highest->sequence &&
           *bytes != std::string_view(*previous).substr(64)))
        return std::unexpected(
            "Release rollback or conflicting metadata was rejected.");
    } else if (error) {
      return std::unexpected(
          "The stored release checkpoint could not be inspected.");
    }
  }
  return release;
}
std::expected<void, std::string>
WriteInstallManifest(const fs::path &archive, const SignedRelease &release) {
  const auto signature = DecodePackageSignature(release.package_signature);
  if (!VerifyReleaseSignature(release.package_manifest, signature))
    return std::unexpected("The package file manifest signature is invalid.");
  if (const auto saved =
          Write(Suffixed(archive, L".manifest.json"), release.package_manifest);
      !saved)
    return std::unexpected(saved.error());
  return Write(Suffixed(archive, L".manifest.json.sig"), signature);
}
std::expected<std::string, std::string>
RunSignedUpdate(const BackgroundUpdateOptions &options) {
  const auto installed = FindChromiumInstallation();
  if (!installed)
    return std::unexpected(
        "A standard per-user Krypton installation was not found.");
  const auto cache = installed->application.parent_path() / "Update";
  std::error_code error;
  fs::create_directories(cache, error);
  if (error)
    return std::unexpected("Could not create the per-user update directory.");
  if (!options.worker) {
    const auto started = RelaunchWorker(cache, options);
    if (!started)
      return std::unexpected(started.error());
    return "Krypton is checking for a signed update in the background.";
  }
  std::array<wchar_t, 32768> own{};
  if (!GetModuleFileNameW(nullptr, own.data(), static_cast<DWORD>(own.size())))
    return std::unexpected("Could not locate the update worker.");
  const fs::path executable(own.data());
  auto signature = executable;
  signature += ".sig";
  if (!VerifyReleaseFile(executable, signature))
    return std::unexpected("The update worker release signature is invalid.");
  auto result = RunWorker(options, *installed, cache);
  if (!result)
    Status(cache, "error", 0, {}, result.error());
  Log(cache, result ? *result : result.error());
  return result;
}
void ReconcileInstalledUpdateStatus(const fs::path &application) noexcept {
  try {
    const auto cache = application.parent_path() / "Update";
    if (!VersionManager::IsPlainDirectory(cache))
      return;
    Handle lock(CreateFileW((cache / "worker.lock").c_str(),
                            GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (lock.get() == INVALID_HANDLE_VALUE)
      return;
    const auto installed = FindChromiumInstallation();
    if (!installed || installed->application != application)
      return;
    std::error_code error;
    if (HasWaitingProgram(application, error) || error)
      return;
    const auto pending = cache / "pending.signed";
    const bool has_pending = fs::exists(pending, error);
    if (error)
      return;
    if (has_pending) {
      const auto release = LoadRelease(pending, true);
      if (!release)
        return;
      const auto next = ParseBrowserVersion(release->version);
      const auto current = ParseBrowserVersion(installed->version);
      if (!next || !current || *next > *current || !fs::remove(pending, error))
        return;
    }
    if (has_pending)
      ClearCompletedContentUpdate(cache);
    Status(cache, "updated", 100, installed->version);
  } catch (...) {
    // Update status is advisory after setup has verified the installation.
  }
}
} // namespace kr::updater::windows
