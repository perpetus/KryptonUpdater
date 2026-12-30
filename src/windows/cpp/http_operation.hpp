#pragma once

// Include after Winsock and WinHTTP.
#include "krypton/updater/windows/locked_file.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>

namespace kr::updater::windows::http_operation {

using Clock = std::chrono::steady_clock;
using Deadline = std::optional<Clock::time_point>;

class TransferWait {
public:
  TransferWait(std::stop_token stop, Deadline deadline = {})
      : stop_(stop), deadline_(deadline), callback_(stop, [this] {
          if (cancelled_)
            SetEvent(cancelled_.get());
        }) {}

  DWORD remaining() const {
    if (!deadline_)
      return INFINITE;
    const auto duration =
        std::chrono::ceil<std::chrono::milliseconds>(*deadline_ - Clock::now());
    return duration.count() > 0 ? static_cast<DWORD>(duration.count()) : 0;
  }

  DWORD check() const {
    if (stop_.stop_requested())
      return ERROR_OPERATION_ABORTED;
    return remaining() == 0 ? ERROR_WINHTTP_TIMEOUT : ERROR_SUCCESS;
  }

  DWORD wait(HANDLE ready) const {
    if (!cancelled_ || !ready)
      return ERROR_NOT_ENOUGH_MEMORY;
    if (const auto error = check())
      return error;
    const HANDLE handles[] = {cancelled_.get(), ready};
    switch (WaitForMultipleObjects(2, handles, FALSE, remaining())) {
    case WAIT_OBJECT_0:
      return ERROR_OPERATION_ABORTED;
    case WAIT_OBJECT_0 + 1:
      return check();
    case WAIT_TIMEOUT:
      return ERROR_WINHTTP_TIMEOUT;
    default:
      return GetLastError();
    }
  }

private:
  std::stop_token stop_;
  Deadline deadline_;
  ScopedFileHandle cancelled_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  std::stop_callback<std::function<void()>> callback_;
};

// WinHTTP owns one reference until HANDLE_CLOSING, including when an
// in-flight read is aborted. Its buffer therefore outlives the caller's wait.
struct AsyncRequest {
  ScopedFileHandle ready{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
  std::array<char, 65536> buffer{};
  DWORD error{};
  DWORD received{};

  static void CALLBACK Notify(HINTERNET, DWORD_PTR context, DWORD status,
                              void *info, DWORD length) {
    if (!context)
      return;
    auto *owner = reinterpret_cast<std::shared_ptr<AsyncRequest> *>(context);
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
      delete owner;
      return;
    }
    auto &request = **owner;
    if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR)
      request.error = static_cast<WINHTTP_ASYNC_RESULT *>(info)->dwError;
    else if (status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE)
      request.received = length;
    else if (status != WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE &&
             status != WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE)
      return;
    SetEvent(request.ready.get());
  }

  DWORD await(BOOL begun, const TransferWait &wait) const {
    if (!begun) {
      const auto immediate = GetLastError();
      if (immediate != ERROR_IO_PENDING)
        return immediate;
    }
    const auto pending = wait.wait(ready.get());
    return pending ? pending : error;
  }
};

} // namespace kr::updater::windows::http_operation
