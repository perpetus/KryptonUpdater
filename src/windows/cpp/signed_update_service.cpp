#include "krypton/updater/windows/signed_update_service.hpp"

#include "krypton/updater/build_target.hpp"
#include "krypton/updater/content_release.hpp"
#include "krypton/updater/release_manifest.hpp"
#include "krypton/updater/updater_engine.hpp"
#include "krypton/updater/windows/atomic_update_file.hpp"
#include "krypton/updater/windows/browser_files.hpp"
#include "krypton/updater/windows/canonical_payload.hpp"
#include "krypton/updater/windows/chromium_install.hpp"
#include "krypton/updater/windows/content_update.hpp"
#include "krypton/updater/windows/http_downloader.hpp"
#include "krypton/updater/windows/install_cleanup.hpp"
#include "krypton/updater/windows/release_security.hpp"
#include "krypton/updater/windows/release_trust.hpp"
#include "krypton/updater/windows/update_floor.hpp"
#include "krypton/updater/windows/update_origin.hpp"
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
constexpr wchar_t kQueuedUpdateEvent[] = L"Local\\KryptonSignedUpdateQueued";

// The first byte belongs to the worker that runs, the second to the one that
// waits for its turn. One waiting worker is enough: it reads the newest
// accepted head only when its turn comes.
std::expected<ScopedFileHandle, unsigned long>
LockWorkerQueue(const fs::path &cache, bool queued) {
  ScopedFileHandle queue(CreateFileW(
      (cache / "worker-queue.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
      FILE_ATTRIBUTE_NORMAL, nullptr));
  if (queue.get() == INVALID_HANDLE_VALUE)
    return std::unexpected(GetLastError());
  OVERLAPPED running{}, waiting{};
  waiting.Offset = 1;
  constexpr DWORD now = LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY;
  if (queued && !LockFileEx(queue.get(), now, 0, 1, 0, &waiting))
    return std::unexpected(GetLastError());
  if (!LockFileEx(queue.get(), queued ? LOCKFILE_EXCLUSIVE_LOCK : now, 0, 1, 0,
                  &running))
    return std::unexpected(GetLastError());
  if (queued)
    UnlockFileEx(queue.get(), 0, 1, 0, &waiting);
  return queue;
}

std::uint64_t Now() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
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
  const auto saved = WriteUpdateFile(cache / "status.json", stream.str());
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
template <class Superseded> struct RequestedRelaunch {
  const fs::path &cache;
  const fs::path &application;
  const Superseded &superseded;
  ~RequestedRelaunch() noexcept {
    try {
      if (!superseded())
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
    // The per-digest staging lock keeps the executable and proof paired.
    const auto staging = OpenUpdateLock(directory / "stage.lock", true);
    if (!staging)
      return std::unexpected("Could not lock the updater staging directory.");
    if (!VerifyReleaseFile(executable, proof)) {
      const auto bytes = ReadBoundedFile(current, 16 * 1024 * 1024);
      const auto signed_proof = ReadBoundedFile(signature, 64);
      if (!bytes || !signed_proof ||
          !VerifyReleaseSignature(*bytes, *signed_proof) ||
          Sha256Bytes(*bytes) != hash || !WriteUpdateFile(executable, *bytes) ||
          !WriteUpdateFile(proof, *signed_proof) ||
          !VerifyReleaseFile(executable, proof))
        return std::unexpected("Could not verify the staged updater worker.");
    }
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
  if (options.queued_head)
    command += L" --queued-head-v1";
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
                                                    const fs::path &cache,
                                                    HANDLE queued,
                                                    const auto &superseded) {
  for (;;) {
    auto processes = BrowserProcesses(application);
    if (!processes)
      return std::unexpected(processes.error());
    if (processes->empty())
      return {};
    Log(cache, "Update verified; waiting for browser processes to exit.");
    for (const auto &process : *processes) {
      const HANDLE events[] = {queued, process.get()};
      for (;;) {
        const auto result = WaitForMultipleObjects(2, events, FALSE, INFINITE);
        if (result == WAIT_OBJECT_0 && !superseded())
          continue;
        if (result != WAIT_OBJECT_0 + 1)
          return std::unexpected(
              "Update wait ended before the browser closed.");
        break;
      }
    }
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
std::expected<std::vector<RM_PROCESS_INFO>, std::string_view>
FindLockOwners(const fs::path &file) {
  DWORD session{};
  wchar_t key[CCH_RM_SESSION_KEY + 1]{};
  if (RmStartSession(&session, 0, key) != ERROR_SUCCESS)
    return std::unexpected("lock owners unavailable");
  struct Session {
    DWORD value;
    ~Session() { RmEndSession(value); }
  } owner{session};
  LPCWSTR path = file.c_str();
  UINT needed{}, count{};
  DWORD reboot{};
  if (RmRegisterResources(session, 1, &path, 0, nullptr, 0, nullptr) !=
      ERROR_SUCCESS)
    return std::unexpected("lock owners unavailable");
  const auto query = RmGetList(session, &needed, &count, nullptr, &reboot);
  if (query == ERROR_SUCCESS)
    return std::vector<RM_PROCESS_INFO>{};
  if (query != ERROR_MORE_DATA || !needed || needed > 1024)
    return std::unexpected("lock owners unavailable");
  std::vector<RM_PROCESS_INFO> owners(needed);
  count = needed;
  if (RmGetList(session, &needed, &count, owners.data(), &reboot) !=
      ERROR_SUCCESS)
    return std::unexpected("lock owners changed");
  owners.resize(count);
  return owners;
}

std::expected<ScopedFileHandle, unsigned long>
LockUpdateWorker(const fs::path &cache, bool queued) {
  const auto path = cache / "worker.lock";
  auto lock = OpenUpdateLock(path, queued);
  if (lock || !queued || lock.error() != ERROR_SHARING_VIOLATION)
    return lock;
  // A helper from before the queue protocol holds only worker.lock.
  // Wait on its process handle, with identity checked against Restart Manager.
  const auto owners = FindLockOwners(path);
  if (!owners)
    return lock;
  for (const auto &owner : *owners) {
    const auto &previous = owner.Process;
    if (previous.dwProcessId == GetCurrentProcessId())
      continue;
    const Handle process(
        OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                    previous.dwProcessId));
    FILETIME created{}, exited{}, kernel{}, user{};
    if (process &&
        GetProcessTimes(process.get(), &created, &exited, &kernel, &user) &&
        CompareFileTime(&created, &previous.ProcessStartTime) == 0)
      WaitForSingleObject(process.get(), INFINITE);
  }
  return OpenUpdateLock(path, true);
}

std::string DescribeLockOwners(const fs::path &file) {
  const auto owners = FindLockOwners(file);
  if (!owners)
    return std::string(owners.error());
  if (owners->empty())
    return "no lock owner reported";
  std::string names;
  for (const auto &owner_info : *owners) {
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
                       const fs::path &cache, HANDLE queued,
                       const auto &superseded) {
  using Clock = std::chrono::steady_clock;
  for (;;) {
    if (const auto exited = WaitForBrowserExit(installed.application, cache,
                                               queued, superseded);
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
      const auto woke = WaitForSingleObject(
          queued, static_cast<DWORD>(
                      std::min(delay, kExecutableLockGrace - waited).count()));
      if (woke == WAIT_OBJECT_0 && superseded())
        return std::unexpected("A newer update was queued.");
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
Download(HttpDownloader &http, const SignedRelease &release,
         const SignedAsset &asset, const fs::path &destination,
         const fs::path &cache, const fs::path &local_source = {}) {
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
  const auto downloaded =
      DownloadUpdateAsset(http, release, asset, cache / "packages", destination,
                          [&](const DownloadProgress &progress) {
                            const auto percent = static_cast<int>(
                                progress.bytes_received * 100 / asset.size);
                            if (percent != last_percent) {
                              last_percent = percent;
                              Status(cache, "downloading", percent);
                            }
                          });
  return downloaded;
}
std::expected<std::string, std::string>
RunWorker(const BackgroundUpdateOptions &options,
          ChromiumInstallation installed, const fs::path &cache, HANDLE queued,
          std::uint64_t &attempted, const auto &superseded) {
  const auto pending_path = cache / "pending.signed";
  std::error_code pending_error;
  if (fs::exists(pending_path, pending_error) && !pending_error) {
    const auto staged = LoadRelease(pending_path, true);
    const auto current = ParseBrowserVersion(installed.version);
    if (staged && current) {
      const auto next = ParseBrowserVersion(staged->version);
      if (next && *next <= *current &&
          fs::remove(pending_path, pending_error) && !pending_error)
        ClearObsoleteContentUpdate(cache, *staged);
    }
  }
  CleanupInstallArtifacts(installed.application);
  g_relaunch_event.reset(CreateEventW(nullptr, TRUE, FALSE,
                                      L"Local\\KryptonSignedUpdateRelaunch"));
  if (!g_relaunch_event)
    return std::unexpected("Could not create the update relaunch event.");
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
    const auto current = ParseBrowserVersion(installed.version);
    if (!current)
      return std::unexpected(current.error());
    std::string bytes;
    std::string proof;
    bool resumed_pending = false;
    if (!options.release_file.empty()) {
      const auto metadata =
          ReadBoundedFile(options.release_file, 16 * 1024 * 1024);
      const auto signature =
          ReadBoundedFile(Suffixed(options.release_file, L".sig"), 64);
      if (!metadata || !signature)
        return std::unexpected(
            "The local signed release is missing or oversized.");
      bytes = *metadata;
      proof = *signature;
    } else {
      std::string cached, validator;
      {
        const auto floor = UpdateFloor::Lock(cache, Now(), true);
        if (!floor)
          return std::unexpected(
              "Could not read the authenticated update floor.");
        cached = floor->head_bytes();
      }
      if (!cached.empty() && automatic_download && !options.queued_head) {
        const auto binding = Sha256Bytes(cached);
        const auto record =
            ReadBoundedFile(cache / "channel-head-v1.etag", 1089);
        if (binding && record && record->starts_with(*binding + "\n"))
          validator = record->substr(65);
      }
      bool older_head = false;
      const auto accept = [&](const DiscoveredHead &found) {
        if (found.head.version < *current) {
          older_head = true;
          return false;
        }
        const auto floor = UpdateFloor::Lock(cache, Now(), true);
        return floor && floor->Allows(found.head, found.envelope, *current) &&
               floor->SaveHead(found.envelope);
      };
      auto discovered = [&]() -> std::expected<DiscoveredHead, std::string> {
        if (!options.queued_head)
          return DiscoverChannelHead(http, Now(), !automatic_download, {},
                                     cached, validator, accept);
        auto accepted = ParseChannelHead(cached, Now());
        if (!accepted)
          return std::unexpected(accepted.error());
        return DiscoveredHead{std::move(*accepted), std::move(cached), {}};
      }();
      if (discovered) {
        attempted = discovered->head.sequence;
        if (options.queued_head && !accept(*discovered))
          return std::unexpected(
              "The queued head was rejected by the rollback floor.");
        if (discovered->primary) {
          const auto tag_file = cache / "channel-head-v1.etag";
          if (discovered->etag.empty() || discovered->etag.size() > 1024) {
            std::error_code ignored;
            fs::remove(tag_file, ignored);
          } else if (const auto binding = Sha256Bytes(discovered->envelope)) {
            const auto entry = *binding + "\n" + discovered->etag;
            if (ReadBoundedFile(tag_file, 1089) != entry)
              (void)WriteUpdateFile(tag_file, entry);
          }
        }
        if (discovered->head.version == *current) {
          Status(cache, "up_to_date", 100, installed.version);
          return "Krypton is up to date.";
        }
        if (options.check_only) {
          Status(cache, "available", 0, discovered->head.version_text);
          return "A verified Krypton update is available: " +
                 discovered->head.version_text;
        }
      } else if (options.queued_head) {
        return std::unexpected(discovered.error());
      } else if (older_head) {
        Status(cache, "up_to_date", 100, installed.version);
        return "Krypton is up to date.";
      }
      const auto details = FetchReleaseDetails(
          http, Now(), discovered ? &discovered->head : nullptr);
      if (details) {
        bytes = details->json;
        proof = details->signature;
      } else if (!discovered && !options.check_only &&
                 fs::exists(pending, error) && !error) {
        const auto saved = ReadBoundedFile(pending, 16 * 1024 * 1024 + 64);
        if (!saved || saved->size() <= 64)
          return std::unexpected("The pending update metadata is invalid.");
        resumed_pending = true;
        bytes = saved->substr(64);
        proof = saved->substr(0, 64);
      } else {
        return std::unexpected(details.error());
      }
    }
    if (!VerifyReleaseSignature(bytes, proof))
      return std::unexpected("Release signature verification failed.");
    const auto release = ParseAnySignedRelease(bytes, Now());
    if (!release)
      return std::unexpected(release.error());
    attempted = release->sequence;
    if (release->schema != 2 && !resumed_pending &&
        options.release_file.empty())
      return std::unexpected("Expected versioned release metadata.");
    const auto next = ParseBrowserVersion(release->version);
    if (!next)
      return std::unexpected(next.error());
    if (*next < *current) {
      Status(cache, "up_to_date", 100, installed.version);
      return "Krypton is up to date.";
    }
    const auto envelope = proof + bytes;
    {
      const auto floor = UpdateFloor::Lock(cache, Now(), true);
      if (!floor || !floor->Allows(*release, bytes))
        return std::unexpected(
            "Release rollback or conflicting metadata was rejected.");
      if (!resumed_pending) {
        if (const auto saved =
                WriteUpdateFile(cache / "accepted.signed", envelope);
            !saved)
          return std::unexpected(saved.error());
      }
    }
    if (*next == *current) {
      Status(cache, "up_to_date", 100, installed.version);
      return "Krypton is up to date.";
    }
    if (options.check_only) {
      Status(cache, "available", 0, release->version);
      return "A verified Krypton update is available: " + release->version;
    }
    const auto archive = packages / (release->full.sha256 + ".7z");
    const auto local_asset = [&](const SignedAsset &asset) {
      return options.release_file.empty()
                 ? fs::path{}
                 : options.release_file.parent_path() / asset.name;
    };
    if (release->schema == 2) {
      const auto staged = StageSignedContent(
          bytes, installed.version, installed.application, cache,
          options.require_delta, Now(),
          [&](const SignedAsset &asset, const fs::path &destination) {
            return Download(http, *release, asset, destination, cache,
                            local_asset(asset));
          },
          [&](std::string_view message) { Log(cache, message); });
      if (!staged)
        return std::unexpected(staged.error());
    } else {
      bool ready =
          !options.require_delta &&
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
          const auto downloaded = Download(http, *release, delta.asset, patch,
                                           cache, local_asset(delta.asset));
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
            Log(cache,
                std::format("Verified {} delta reconstruction completed: "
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
        const auto downloaded = Download(http, *release, release->full, archive,
                                         cache, local_asset(release->full));
        if (!downloaded)
          return std::unexpected(downloaded.error());
        Log(cache, "Full signed update package downloaded and verified.");
      }
    }
    if (const auto saved = WriteUpdateFile(pending, envelope); !saved)
      return std::unexpected(saved.error());
  }
  const auto ReadyRelease = [&]() -> std::expected<SignedRelease, std::string> {
    const auto envelope = ReadBoundedFile(pending, 16 * 1024 * 1024 + 64);
    if (!envelope || envelope->size() <= 64)
      return std::unexpected("The pending release is missing.");
    const auto json = std::string_view(*envelope).substr(64);
    if (!VerifyReleaseSignature(json,
                                std::string_view(*envelope).substr(0, 64)))
      return std::unexpected("The pending release signature is invalid.");
    auto release = ParseAnySignedRelease(json, Now());
    const auto floor = UpdateFloor::Lock(cache, Now(), true);
    if (!release || !floor || !floor->Allows(*release, json))
      return std::unexpected("The pending release is invalid or superseded.");
    return release;
  };
  auto release = ReadyRelease();
  if (!release)
    return std::unexpected(release.error());
  attempted = release->sequence;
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
        !HasWaitingProgram(latest_install->application, error) && !error) {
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
  if (const auto waited =
          WaitForExecutableLocks(installed, cache, queued, superseded);
      !waited) {
    // The update stays staged; still reopen a browser the user relaunched.
    if (!superseded())
      FinishRequestedRelaunch(cache, installed.application);
    return std::unexpected(waited.error());
  }
  const RequestedRelaunch relaunch{cache, installed.application, superseded};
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
  const auto refreshed = ReadyRelease();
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
        *release, current_install->version, current_install->application, cache,
        pending, options.require_delta, Now(),
        [&](const SignedAsset &asset, const fs::path &destination) {
          const auto local =
              options.release_file.empty()
                  ? fs::path{}
                  : options.release_file.parent_path() / asset.name;
          return Download(http, *release, asset, destination, cache, local);
        },
        [&](std::string_view message) { Log(cache, message); });
    if (!ready)
      return std::unexpected(ready.error());
    engine_options.prepared_update = std::move(*ready);
  } else {
    const auto archive = packages / (release->full.sha256 + ".7z");
    if (!FileMatches(archive, release->full.size, release->full.sha256))
      return std::unexpected(
          "The staged update no longer matches its signed hash.");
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
  const auto final_release = ReadyRelease();
  if (!final_release || final_release->sequence != release->sequence)
    return std::unexpected(
        "The pending release was superseded before installation.");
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
FetchInstallRelease(std::stop_token stop, bool discovery_only) {
  HttpDownloader http;
  const auto installed = FindChromiumInstallation();
  const auto current =
      installed ? ParseBrowserVersion(installed->version)
                : std::expected<BrowserVersion, std::string>(BrowserVersion{});
  if (!current)
    return std::unexpected(current.error());
  std::filesystem::path cache;
  if (installed) {
    cache = installed->application.parent_path() / "Update";
    std::error_code error;
    fs::create_directories(cache, error);
    if (error)
      return std::unexpected("Could not open the update checkpoint directory.");
  }
  bool older_head = false;
  const auto accept = [&](const DiscoveredHead &found) {
    if (found.head.version < *current) {
      older_head = true;
      return false;
    }
    if (!installed)
      return true;
    const auto floor = UpdateFloor::Lock(cache, Now(), true);
    return floor && floor->Allows(found.head, found.envelope, *current) &&
           floor->SaveHead(found.envelope);
  };
  const auto discovered =
      DiscoverChannelHead(http, Now(), true, stop, {}, {}, accept);
  if ((discovered &&
       (discovery_only || discovered->head.version == *current)) ||
      (!discovered && older_head)) {
    SignedRelease result;
    result.version =
        discovered ? discovered->head.version_text : installed->version;
    return result;
  }
  auto details = FetchReleaseDetails(
      http, Now(), discovered ? &discovered->head : nullptr, stop);
  if (!details)
    return std::unexpected(details.error());
  const auto next = ParseBrowserVersion(details->release.version);
  if (!next)
    return std::unexpected(next.error());
  if (*next < *current) {
    SignedRelease result;
    result.version = installed->version;
    return result;
  }
  if (installed) {
    const auto floor = UpdateFloor::Lock(cache, Now(), true);
    if (!floor || !floor->Allows(details->release, details->json))
      return std::unexpected(
          "Release rollback or conflicting metadata was rejected.");
    if (const auto saved = WriteUpdateFile(cache / "accepted.signed",
                                           details->signature + details->json);
        !saved)
      return std::unexpected(saved.error());
  }
  return std::move(details->release);
}

unsigned long AcceptBrowserHead(const std::filesystem::path &file,
                                BackgroundUpdateOptions options) {
  const auto installed = FindChromiumInstallation();
  if (!installed)
    return 1;
  const auto current = ParseBrowserVersion(installed->version);
  if (!current)
    return 1;
  std::error_code error;
  const auto input = LockFileForVerification(file);
  if (!input || GetFileType(input.get()) != FILE_TYPE_DISK)
    return 1;
  std::array<char, kChannelHeadLimit + 1> buffer{};
  DWORD size{};
  if (!ReadFile(input.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
                &size, nullptr))
    return 1;
  if (size > kChannelHeadLimit)
    return ERROR_INVALID_DATA;
  const std::string_view candidate(buffer.data(), size);
  const auto head = ParseChannelHead(candidate, Now());
  if (!head)
    return ERROR_INVALID_DATA;
  const auto cache = installed->application.parent_path() / "Update";
  fs::create_directories(cache, error);
  if (error)
    return 1;
  {
    const auto floor = UpdateFloor::Lock(cache, Now());
    if (!floor)
      return floor.error() == ERROR_SHARING_VIOLATION ? ERROR_SHARING_VIOLATION
                                                      : 1;
    if (!floor->Allows(*head, candidate, *current))
      return ERROR_INVALID_DATA;
    if (!floor->SaveHead(candidate))
      return 1;
  }
  if (head->version == *current || options.check_only)
    return 0;
  options.queued_head = true;
  const auto launched = RelaunchWorker(cache, options);
  if (launched) {
    const Handle queued(
        CreateEventW(nullptr, FALSE, FALSE, kQueuedUpdateEvent));
    if (queued)
      SetEvent(queued.get());
  }
  return launched ? 0 : 1;
}

std::expected<void, std::string>
WriteInstallManifest(const fs::path &archive, const SignedRelease &release) {
  const auto signature = DecodePackageSignature(release.package_signature);
  if (!VerifyReleaseSignature(release.package_manifest, signature))
    return std::unexpected("The package file manifest signature is invalid.");
  if (const auto saved = WriteUpdateFile(Suffixed(archive, L".manifest.json"),
                                         release.package_manifest);
      !saved)
    return std::unexpected(saved.error());
  return WriteUpdateFile(Suffixed(archive, L".manifest.json.sig"), signature);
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
  const auto queue = LockWorkerQueue(cache, options.queued_head);
  if (!queue) {
    if (queue.error() == ERROR_LOCK_VIOLATION)
      return "An update worker is already running.";
    return std::unexpected("Could not enter the update worker queue.");
  }
  const auto lock = LockUpdateWorker(cache, options.queued_head);
  if (!lock) {
    if (lock.error() == ERROR_SHARING_VIOLATION)
      return options.queued_head
                 ? "The accepted head is retained while an older helper runs."
                 : "An update worker is already running.";
    return std::unexpected("Could not enter the update worker.");
  }
  const auto latest = FindChromiumInstallation();
  if (!latest || latest->application != installed->application)
    return std::unexpected(
        "The installation changed before the worker started.");
  const Handle queued(CreateEventW(nullptr, FALSE, FALSE, kQueuedUpdateEvent));
  if (!queued)
    return std::unexpected("Could not create the update queue event.");
  std::uint64_t attempted{};
  const auto superseded = [&]() {
    const auto floor = UpdateFloor::Lock(cache, Now(), true);
    return attempted && floor && floor->head_sequence() > attempted;
  };
  auto result =
      RunWorker(options, *latest, cache, queued.get(), attempted, superseded);
  if (!result) {
    if (superseded())
      result = "A newer accepted update superseded this worker.";
    else
      Status(cache, "error", 0, {}, result.error());
  }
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
