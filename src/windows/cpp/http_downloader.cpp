#include "krypton/updater/windows/http_downloader.hpp"
#include "krypton/updater/windows/os_capability.hpp"
#include "krypton/updater/windows/release_security.hpp"
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
// clang-format on
#include "http_operation.hpp"
#include <Poco/URI.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <fstream>
#include <memory>
#include <random>
#include <utility>
#include <vector>

namespace kr::updater::windows {
namespace {
using http_operation::AsyncRequest;
using http_operation::Clock;
using http_operation::Deadline;
using http_operation::TransferWait;
struct InternetCloser {
  void operator()(void *handle) const {
    if (handle)
      WinHttpCloseHandle(handle);
  }
};
using Internet = std::unique_ptr<void, InternetCloser>;
struct Request {
  Internet connection;
  Internet handle;
  std::shared_ptr<AsyncRequest> async;
  std::string host;
  DWORD status{};
};

// Only log DNS hostnames. The final label must begin with a letter to exclude
// IPv4 literals, including shortened, octal and hexadecimal forms.
std::string HostForLog(std::wstring_view host) {
  if (host.ends_with(L'.'))
    host.remove_suffix(1);
  if (host.empty() || host.size() > 253 || host.starts_with(L'.') ||
      host.ends_with(L'.') || host.starts_with(L'-') || host.ends_with(L'-') ||
      host.find(L"..") != std::wstring_view::npos ||
      host.find(L".-") != std::wstring_view::npos ||
      host.find(L"-.") != std::wstring_view::npos)
    return {};
  const auto ascii_letter = [](wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
  };
  const auto dot = host.find_last_of(L'.');
  if (dot == std::wstring_view::npos || !ascii_letter(host[dot + 1]))
    return {};
  std::string result;
  result.reserve(host.size());
  for (const auto c : host) {
    if (!ascii_letter(c) && !(c >= L'0' && c <= L'9') && c != L'.' && c != L'-')
      return {};
    result.push_back(
        static_cast<char>(c >= L'A' && c <= L'Z' ? c + L'a' - L'A' : c));
  }
  return result;
}

std::string EffectiveHost(void *request) {
  if (!request)
    return {};
  DWORD bytes = 0;
  if (WinHttpQueryOption(request, WINHTTP_OPTION_URL, nullptr, &bytes) ||
      GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes < sizeof(wchar_t) ||
      bytes > 64 * 1024 || bytes % sizeof(wchar_t) != 0)
    return {};
  std::wstring url(bytes / sizeof(wchar_t), L'\0');
  if (!WinHttpQueryOption(request, WINHTTP_OPTION_URL, url.data(), &bytes))
    return {};
  url.resize(
      std::min(url.size(), static_cast<size_t>(bytes) / sizeof(wchar_t)));
  const auto end = url.find_first_of(L"?#\0", 0, 3);
  if (end != std::wstring::npos)
    url.resize(end);
  URL_COMPONENTS parts{};
  parts.dwStructSize = sizeof(parts);
  parts.dwHostNameLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0,
                       &parts) ||
      !parts.dwHostNameLength)
    return {};
  return HostForLog({parts.lpszHostName, parts.dwHostNameLength});
}

HttpFailure RequestFailure(const Request &request, DWORD error) {
  HttpFailure failure{error == ERROR_OPERATION_ABORTED
                          ? HttpError::kCancelled
                          : HttpError::kRequestFailed};
  failure.native_error = error;
  failure.request_host = request.host;
  auto effective = EffectiveHost(request.handle.get());
  if (effective != request.host)
    failure.redirected_host = std::move(effective);
  return failure;
}

std::string_view WinHttpErrorName(DWORD error) {
  switch (error) {
  case ERROR_WINHTTP_TIMEOUT:
    return "ERROR_WINHTTP_TIMEOUT";
  case ERROR_WINHTTP_NAME_NOT_RESOLVED:
    return "ERROR_WINHTTP_NAME_NOT_RESOLVED";
  case ERROR_WINHTTP_CANNOT_CONNECT:
    return "ERROR_WINHTTP_CANNOT_CONNECT";
  case ERROR_WINHTTP_CONNECTION_ERROR:
    return "ERROR_WINHTTP_CONNECTION_ERROR";
  case ERROR_WINHTTP_SECURE_FAILURE:
    return "ERROR_WINHTTP_SECURE_FAILURE";
  default:
    return "unmapped WinHTTP error";
  }
}

std::wstring Header(const Request &request, DWORD header) {
  DWORD size{};
  if (WinHttpQueryHeaders(request.handle.get(), header,
                          WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size,
                          WINHTTP_NO_HEADER_INDEX) ||
      GetLastError() != ERROR_INSUFFICIENT_BUFFER || size > 32 * 1024 ||
      size < sizeof(wchar_t))
    return {};
  std::wstring text(size / sizeof(wchar_t), L'\0');
  if (!WinHttpQueryHeaders(request.handle.get(), header,
                           WINHTTP_HEADER_NAME_BY_INDEX, text.data(), &size,
                           WINHTTP_NO_HEADER_INDEX))
    return {};
  text.resize(size / sizeof(wchar_t));
  return text;
}

std::string AsciiHeader(const Request &request, DWORD header) {
  const auto value = Header(request, header);
  if (std::ranges::any_of(value,
                          [](wchar_t ch) { return ch < 32 || ch >= 127; }))
    return {};
  std::string ascii;
  ascii.reserve(value.size());
  for (const auto ch : value)
    ascii.push_back(static_cast<char>(ch));
  return ascii;
}

bool IsGitHubHost(std::string_view host) {
  return host == "github.com" || host == "api.github.com" ||
         host.ends_with(".githubusercontent.com");
}

std::vector<std::wstring> ResolveGitHub(const std::wstring &host,
                                        const TransferWait &wait) {
  WSADATA data{};
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
    return {};
  struct WinsockCleanup {
    ~WinsockCleanup() { WSACleanup(); }
  } winsock;
  ADDRINFOEXW hints{};
  hints.ai_flags = AI_ADDRCONFIG;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  ADDRINFOEXW *raw{};
  const ScopedFileHandle ready(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!ready)
    return {};
  OVERLAPPED completion{};
  completion.hEvent = ready.get();
  HANDLE cancel{};
  int result = GetAddrInfoExW(host.c_str(), nullptr, NS_DNS, nullptr, &hints,
                              &raw, nullptr, &completion, nullptr, &cancel);
  if (result == WSA_IO_PENDING) {
    if (wait.wait(ready.get()) != ERROR_SUCCESS) {
      GetAddrInfoExCancel(&cancel);
      // Winsock still owns the OVERLAPPED until completion.
      WaitForSingleObject(ready.get(), INFINITE);
    }
    result = GetAddrInfoExOverlappedResult(&completion);
  }
  const std::unique_ptr<ADDRINFOEXW, decltype(&FreeAddrInfoExW)> addresses(
      raw, FreeAddrInfoExW);
  if (result != 0)
    return {};
  std::vector<std::wstring> found;
  for (auto *next = addresses.get(); next && found.size() < 16;
       next = next->ai_next) {
    std::array<wchar_t, NI_MAXHOST> numeric{};
    if (GetNameInfoW(next->ai_addr, static_cast<socklen_t>(next->ai_addrlen),
                     numeric.data(), static_cast<DWORD>(numeric.size()),
                     nullptr, 0, NI_NUMERICHOST) == 0 &&
        !std::ranges::contains(found, std::wstring_view(numeric.data())))
      found.emplace_back(numeric.data());
  }
  std::mt19937 random(std::random_device{}());
  std::ranges::shuffle(found, random);
  return found;
}

std::expected<Request, HttpFailure>
OpenAddress(void *session, const std::wstring &host, const std::wstring &path,
            const std::wstring &address, const std::wstring &headers,
            const TransferWait &wait, bool &system_dns) {
  Request request;
  request.host = HostForLog(host);
  request.connection.reset(
      WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
  if (!request.connection)
    return std::unexpected(HttpError::kConnectionFailed);
  request.handle.reset(WinHttpOpenRequest(
      request.connection.get(), L"GET", path.c_str(), nullptr,
      WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
  if (!request.handle)
    return std::unexpected(RequestFailure(request, GetLastError()));
  const auto remaining = wait.remaining();
  const auto cap = [remaining](DWORD milliseconds) {
    return static_cast<int>(std::min(remaining, milliseconds));
  };
  if (!WinHttpSetTimeouts(request.handle.get(), cap(10000), cap(3000),
                          cap(30000), cap(30000)))
    return std::unexpected(RequestFailure(request, GetLastError()));
  DWORD autologon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
  DWORD disabled = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION |
                   WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_KEEP_ALIVE;
  if (!WinHttpSetOption(request.handle.get(), WINHTTP_OPTION_AUTOLOGON_POLICY,
                        &autologon, sizeof(autologon)) ||
      !WinHttpSetOption(request.handle.get(), WINHTTP_OPTION_DISABLE_FEATURE,
                        &disabled, sizeof(disabled)))
    return std::unexpected(RequestFailure(request, GetLastError()));
  // Override only DNS. WinHTTP retains the URL host for TLS and HTTP.
  if (!address.empty() &&
      !WinHttpSetOption(
          request.handle.get(), WINHTTP_OPTION_RESOLUTION_HOSTNAME,
          const_cast<wchar_t *>(address.c_str()),
          static_cast<DWORD>((address.size() + 1) * sizeof(wchar_t)))) {
    const auto error = GetLastError();
    if (error != ERROR_WINHTTP_INVALID_OPTION &&
        error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED)
      return std::unexpected(RequestFailure(request, error));
    system_dns = true;
  }
  if (!system_dns) {
    DWORD attempts = 1;
    if (!WinHttpSetOption(request.handle.get(), WINHTTP_OPTION_CONNECT_RETRIES,
                          &attempts, sizeof(attempts)))
      return std::unexpected(RequestFailure(request, GetLastError()));
  }
  request.async = std::make_shared<AsyncRequest>();
  if (!request.async->ready ||
      WinHttpSetStatusCallback(request.handle.get(), AsyncRequest::Notify,
                               WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS |
                                   WINHTTP_CALLBACK_FLAG_HANDLES,
                               0) == WINHTTP_INVALID_STATUS_CALLBACK)
    return std::unexpected(RequestFailure(request, GetLastError()));
  auto owner = std::make_unique<std::shared_ptr<AsyncRequest>>(request.async);
  DWORD_PTR context = reinterpret_cast<DWORD_PTR>(owner.get());
  if (!WinHttpSetOption(request.handle.get(), WINHTTP_OPTION_CONTEXT_VALUE,
                        &context, sizeof(context)))
    return std::unexpected(RequestFailure(request, GetLastError()));
  owner.release(); // Released by WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING.
  if (const auto error = request.async->await(
          WinHttpSendRequest(request.handle.get(), headers.c_str(),
                             static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0,
                             0, context),
          wait))
    return std::unexpected(RequestFailure(request, error));
  if (const auto error = request.async->await(
          WinHttpReceiveResponse(request.handle.get(), nullptr), wait))
    return std::unexpected(RequestFailure(request, error));
  DWORD size = sizeof(request.status);
  if (!WinHttpQueryHeaders(request.handle.get(),
                           WINHTTP_QUERY_STATUS_CODE |
                               WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &request.status, &size,
                           WINHTTP_NO_HEADER_INDEX))
    return std::unexpected(RequestFailure(request, GetLastError()));
  return request;
}

std::expected<Request, HttpFailure> Open(void *session, std::string_view url,
                                         const std::wstring &extra,
                                         const TransferWait &wait) {
  if (!session)
    return std::unexpected(HttpError::kConnectionFailed);
  auto endpoint = std::string(url);
  for (int hop = 0; hop <= 5; ++hop) {
    if (const auto error = wait.check())
      return std::unexpected(RequestFailure(Request{}, error));
    if (!endpoint.starts_with("https://") || endpoint.size() > 16384 ||
        std::ranges::any_of(endpoint, [](unsigned char ch) {
          return ch <= 32 || ch >= 127 || ch == '\\';
        }))
      return std::unexpected(HttpError::kInvalidUrl);
    const std::wstring wide(endpoint.begin(), endpoint.end());
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwSchemeLength = parts.dwHostNameLength = parts.dwUrlPathLength =
        parts.dwExtraInfoLength = parts.dwUserNameLength =
            parts.dwPasswordLength = static_cast<DWORD>(-1);
    const auto authority = std::string_view(endpoint).substr(8);
    if (!WinHttpCrackUrl(wide.c_str(), static_cast<DWORD>(wide.size()), 0,
                         &parts) ||
        parts.nScheme != INTERNET_SCHEME_HTTPS || !parts.dwHostNameLength ||
        parts.nPort != INTERNET_DEFAULT_HTTPS_PORT || parts.dwUserNameLength ||
        parts.dwPasswordLength || endpoint.contains('#') ||
        authority.substr(0, authority.find_first_of("/?")).contains('@'))
      return std::unexpected(HttpError::kInvalidUrl);
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path =
        parts.dwUrlPathLength
            ? std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength)
            : L"/";
    if (parts.dwExtraInfoLength)
      path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    auto addresses = wait.remaining() == INFINITE &&
                             GetWindowsBuildNumber() >= 19043 &&
                             IsGitHubHost(HostForLog(host))
                         ? ResolveGitHub(host, wait)
                         : std::vector<std::wstring>{};
    if (addresses.empty())
      addresses
          .emplace_back(); // WinHTTP retains system resolution on older builds.
    std::expected<Request, HttpFailure> request =
        std::unexpected(HttpError::kConnectionFailed);
    const auto headers =
        L"Accept: application/octet-stream\r\nAccept-Encoding: identity\r\n" +
        extra;
    for (const auto &address : addresses) {
      if (const auto error = wait.check())
        return std::unexpected(RequestFailure(Request{}, error));
      bool system_dns = address.empty();
      request =
          OpenAddress(session, host, path, address, headers, wait, system_dns);
      if (request || system_dns ||
          request.error().native_error == ERROR_WINHTTP_SECURE_FAILURE)
        break;
    }
    if (!request)
      return std::unexpected(request.error());
    const auto status = request->status;
    if (status != 301 && status != 302 && status != 303 && status != 307 &&
        status != 308)
      return request;
    const auto location = AsciiHeader(*request, WINHTTP_QUERY_LOCATION);
    if (location.empty())
      break;
    try {
      Poco::URI redirect(endpoint);
      redirect.resolve(location);
      endpoint = redirect.toString();
    } catch (const std::exception &) {
      break;
    }
  }
  return std::unexpected(HttpError::kHttpError);
}

HttpFailure StatusFailure(DWORD status) {
  return status == 404 ? HttpError::kNotFound : HttpError::kHttpError;
}
} // namespace

std::string DescribeHttpFailure(const HttpFailure &failure) {
  std::string result(HttpErrorToString(failure.kind));
  if (failure.native_error) {
    result += std::format(" (WinHTTP {} {})", failure.native_error,
                          WinHttpErrorName(failure.native_error));
    if (!failure.request_host.empty())
      result += std::format(", host {}", failure.request_host);
    if (!failure.redirected_host.empty())
      result += std::format(", redirected host {}", failure.redirected_host);
  }
  return result;
}
HttpDownloader::HttpDownloader() {
  session_handle_ = WinHttpOpen(
      L"KryptonUpdater/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
  if (!session_handle_)
    return;
  DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
  if (GetWindowsBuildNumber() >= 22000)
    tls |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
  auto protocols_set = WinHttpSetOption(
      session_handle_, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof(tls));
  if (!protocols_set && (tls & WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3)) {
    tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    protocols_set = WinHttpSetOption(
        session_handle_, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof(tls));
  }
  BOOL fast_fallback = TRUE;
  (void)WinHttpSetOption(session_handle_, WINHTTP_OPTION_IPV6_FAST_FALLBACK,
                         &fast_fallback, sizeof(fast_fallback));
  DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  DWORD connect_ms = 3000;
  if (!protocols_set ||
      !WinHttpSetOption(session_handle_, WINHTTP_OPTION_REDIRECT_POLICY,
                        &redirects, sizeof(redirects)) ||
      !WinHttpSetTimeouts(session_handle_, 10000, static_cast<int>(connect_ms),
                          30000, 30000) ||
      !WinHttpSetOption(session_handle_, WINHTTP_OPTION_CONNECT_TIMEOUT,
                        &connect_ms, sizeof(connect_ms))) {
    WinHttpCloseHandle(session_handle_);
    session_handle_ = nullptr;
  }
}
HttpDownloader::~HttpDownloader() {
  if (session_handle_)
    WinHttpCloseHandle(session_handle_);
}
std::expected<std::string, HttpFailure>
HttpDownloader::GetString(std::string_view url, std::stop_token stop) {
  auto response = GetResponse(url, 16 * 1024 * 1024, stop);
  if (!response)
    return std::unexpected(response.error());
  if (response->status != 200)
    return std::unexpected(StatusFailure(response->status));
  return std::move(response->body);
}

std::expected<HttpResponse, HttpFailure>
HttpDownloader::GetResponse(std::string_view url, std::size_t limit,
                            std::stop_token stop, std::string_view etag,
                            bool no_cache, Deadline deadline) {
  std::wstring headers;
  if (no_cache)
    headers = L"Cache-Control: no-cache\r\n";
  else if (!etag.empty() && etag.size() <= 1024 &&
           std::ranges::all_of(
               etag, [](unsigned char c) { return c >= 32 && c < 127; })) {
    headers = L"If-None-Match: ";
    headers.append(etag.begin(), etag.end());
    headers.append(L"\r\n");
  }
  const TransferWait wait(stop, deadline);
  auto request = Open(session_handle_, url, headers, wait);
  if (!request)
    return std::unexpected(request.error());
  HttpResponse response{request->status,
                        {},
                        AsciiHeader(*request, WINHTTP_QUERY_ETAG),
                        AsciiHeader(*request, WINHTTP_QUERY_RETRY_AFTER)};
  if (response.status != 200)
    return response;
  for (;;) {
    if (const auto error = wait.check())
      return std::unexpected(RequestFailure(*request, error));
    auto &state = *request->async;
    if (const auto error = state.await(
            WinHttpReadData(request->handle.get(), state.buffer.data(),
                            static_cast<DWORD>(state.buffer.size()), nullptr),
            wait))
      return std::unexpected(RequestFailure(*request, error));
    if (!state.received)
      return response;
    if (state.received > limit - response.body.size())
      return std::unexpected(HttpError::kHttpError);
    response.body.append(state.buffer.data(), state.received);
  }
}

std::expected<DownloadResult, HttpFailure> HttpDownloader::DownloadToFile(
    std::string_view url, const std::filesystem::path &destination,
    DownloadProgressCallback progress, std::stop_token stop,
    std::uint64_t max_bytes, bool resume) {
  std::error_code file_error;
  auto offset =
      resume ? std::filesystem::file_size(destination, file_error) : 0;
  if (file_error || offset >= max_bytes)
    offset = 0;
  const auto range =
      offset ? std::format(L"Range: bytes={}-\r\n", offset) : std::wstring{};
  const TransferWait wait(stop);
  auto request = Open(session_handle_, url, range, wait);
  if (request && offset &&
      (request->status == 416 ||
       (request->status == 206 &&
        AsciiHeader(*request, WINHTTP_QUERY_CONTENT_RANGE) !=
            std::format("bytes {}-{}/{}", offset, max_bytes - 1, max_bytes)))) {
    request = Open(session_handle_, url, {}, wait);
    offset = 0;
  }
  if (!request)
    return std::unexpected(request.error());
  if (request->status == 200)
    offset = 0;
  else if (request->status != 206 || !offset)
    return std::unexpected(StatusFailure(request->status));
  std::ofstream output(destination,
                       std::ios::binary |
                           (offset ? std::ios::app : std::ios::trunc));
  if (!output)
    return std::unexpected(HttpError::kFileWriteFailed);
  std::uint64_t received = offset;
  const auto started = std::chrono::steady_clock::now();
  for (;;) {
    if (const auto error = wait.check())
      return std::unexpected(RequestFailure(*request, error));
    auto &state = *request->async;
    if (const auto error = state.await(
            WinHttpReadData(request->handle.get(), state.buffer.data(),
                            static_cast<DWORD>(state.buffer.size()), nullptr),
            wait))
      return std::unexpected(RequestFailure(*request, error));
    const DWORD count = state.received;
    if (!count)
      break;
    if (count > max_bytes - received)
      return std::unexpected(HttpError::kHttpError);
    if (!output.write(request->async->buffer.data(), count))
      return std::unexpected(HttpError::kFileWriteFailed);
    received += count;
    if (progress) {
      const auto elapsed = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - started)
                               .count();
      progress(
          {received, max_bytes,
           elapsed > 0 ? static_cast<double>(received - offset) / elapsed : 0});
    }
  }
  output.close();
  if (!output)
    return std::unexpected(HttpError::kFileWriteFailed);
  if (resume && received != max_bytes)
    return std::unexpected(HttpError::kRequestFailed);
  const auto hash = Sha256File(destination);
  if (!hash)
    return std::unexpected(HttpError::kFileWriteFailed);
  return DownloadResult{received, *hash};
}
} // namespace kr::updater::windows
