#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace kr::updater::windows {

struct DownloadProgress {
  std::uint64_t bytes_received = 0;
  std::uint64_t total_bytes = 0;
  double bytes_per_second = 0.0;
};

struct DownloadResult {
  std::uint64_t bytes_downloaded = 0;
  std::string sha256_hex;
};

struct HttpResponse {
  std::uint32_t status{};
  std::string body;
  std::string etag;
  std::string retry_after;
};

enum class HttpError {
  kSuccess,
  kInvalidUrl,
  kConnectionFailed,
  kRequestFailed,
  kHttpError,
  kNotFound,
  kFileWriteFailed,
  kCancelled
};

struct HttpFailure {
  HttpFailure(HttpError kind) : kind(kind) {}

  HttpError kind;
  std::uint32_t native_error = 0;
  std::string request_host;
  std::string redirected_host;
};

[[nodiscard]] std::string DescribeHttpFailure(const HttpFailure &failure);

[[nodiscard]] constexpr std::string_view
HttpErrorToString(HttpError err) noexcept {
  switch (err) {
  case HttpError::kSuccess:
    return "Success";
  case HttpError::kInvalidUrl:
    return "Invalid URL provided";
  case HttpError::kConnectionFailed:
    return "Could not establish network connection";
  case HttpError::kRequestFailed:
    return "HTTP request transmission failed";
  case HttpError::kHttpError:
    return "Server returned an HTTP error response";
  case HttpError::kNotFound:
    return "The requested resource was not found (HTTP 404)";
  case HttpError::kFileWriteFailed:
    return "Could not write downloaded data to destination file";
  case HttpError::kCancelled:
    return "Download was cancelled by user";
  }
  return "Unknown HTTP error";
}

using DownloadProgressCallback =
    std::function<void(const DownloadProgress &progress)>;

class HttpDownloader {
public:
  HttpDownloader();
  ~HttpDownloader();

  // Downloads directly to disk with streaming SHA-256 calculation
  [[nodiscard]] std::expected<DownloadResult, HttpFailure> DownloadToFile(
      std::string_view url, const std::filesystem::path &destination_path,
      DownloadProgressCallback progress_cb = nullptr,
      std::stop_token stop_token = {},
      std::uint64_t max_bytes = 2ull * 1024 * 1024 * 1024, bool resume = false);

  [[nodiscard]] std::expected<HttpResponse, HttpFailure> GetResponse(
      std::string_view url, std::size_t limit, std::stop_token stop = {},
      std::string_view etag = {}, bool no_cache = false,
      std::optional<std::chrono::steady_clock::time_point> deadline = {});

  // Fetches small text responses (e.g. GitHub Releases JSON)
  [[nodiscard]] std::expected<std::string, HttpFailure>
  GetString(std::string_view url, std::stop_token stop_token = {});

private:
  void *session_handle_{nullptr};
};

} // namespace kr::updater::windows
