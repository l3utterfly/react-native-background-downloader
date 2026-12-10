#include "pch.h"

#include "DirectDownload.h"

#include <winhttp.h>

#include <chrono>
#include <fstream>
#include <thread>
#include <vector>

namespace winrt::BackgroundDownloaderWindows
{

namespace {

// A stalled connection gives up after this long without a byte, then counts as a failed attempt.
constexpr DWORD TimeoutMilliseconds = 30'000;
// Attempts in a row that made no progress before the download fails. With the delay between them
// and the timeouts above, a dead network is reported after a few minutes, as the BITS path does.
constexpr int MaxAttemptsWithoutProgress = 5;
constexpr auto RetryDelay = std::chrono::seconds{5};
constexpr DWORD ReadBufferSize = 256 * 1024;

// BITS reports an HTTP status as BG_E_HTTP_ERROR_xxx; the direct path does the same so that JS sees
// one kind of code whichever path ran.
constexpr int32_t HttpErrorBase = static_cast<int32_t>(0x80190000);

struct InternetHandle
{
  HINTERNET handle{nullptr};

  InternetHandle() = default;
  explicit InternetHandle(HINTERNET value) noexcept : handle{value} {}
  InternetHandle(InternetHandle const &) = delete;
  InternetHandle &operator=(InternetHandle const &) = delete;
  ~InternetHandle()
  {
    if (handle != nullptr) {
      ::WinHttpCloseHandle(handle);
    }
  }
  explicit operator bool() const noexcept
  {
    return handle != nullptr;
  }
};

std::string Narrow(std::wstring_view text)
{
  if (text.empty()) {
    return {};
  }
  const auto size =
      ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string result(static_cast<size_t>(size), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
  return result;
}

// WinHTTP's messages live in winhttp.dll, not the system table.
std::string WinHttpMessage(DWORD error)
{
  wchar_t *buffer = nullptr;
  const auto length = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_HMODULE |
          FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
      ::GetModuleHandleW(L"winhttp.dll"), error, 0, reinterpret_cast<wchar_t *>(&buffer), 0, nullptr);
  std::wstring text = length > 0 && buffer != nullptr ? std::wstring{buffer, length} : std::wstring{};
  ::LocalFree(buffer);
  while (!text.empty() && (text.back() == L'\n' || text.back() == L'\r' || text.back() == L' ')) {
    text.pop_back();
  }
  if (text.empty()) {
    text = L"Network error " + std::to_wstring(error);
  }
  return Narrow(text);
}

// A bad URL or a certificate the machine does not trust will not get better by trying again.
bool IsPermanent(DWORD error) noexcept
{
  switch (error) {
    case ERROR_WINHTTP_INVALID_URL:
    case ERROR_WINHTTP_UNRECOGNIZED_SCHEME:
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_REVOKED:
    case ERROR_WINHTTP_SECURE_INVALID_CA:
    case ERROR_WINHTTP_SECURE_INVALID_CERT:
    case ERROR_WINHTTP_REDIRECT_FAILED:
    case ERROR_WINHTTP_LOGIN_FAILURE:
      return true;
    default:
      return false;
  }
}

bool IsRetryableStatus(DWORD status) noexcept
{
  return status == 408 || status == 429 || status >= 500;
}

std::wstring QueryString(HINTERNET request, DWORD info)
{
  DWORD size = 0;
  ::WinHttpQueryHeaders(request, info, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size, WINHTTP_NO_HEADER_INDEX);
  if (size == 0) {
    return {};
  }
  std::wstring value(size / sizeof(wchar_t), L'\0');
  if (!::WinHttpQueryHeaders(request, info, WINHTTP_HEADER_NAME_BY_INDEX, value.data(), &size, WINHTTP_NO_HEADER_INDEX)) {
    return {};
  }
  value.resize(size / sizeof(wchar_t));
  return value;
}

} // namespace

DirectDownload::DirectDownload(std::wstring url, std::wstring headers, std::filesystem::path destination)
    : m_url{std::move(url)}, m_headers{std::move(headers)}, m_destination{std::move(destination)}
{
  // One partial file per transfer object: a download replaced under the same id can still be
  // winding down on its own thread, and the two must not write into one file. The app's download
  // manager sweeps whatever is left in its staging folder after a crash.
  static std::atomic<uint32_t> counter{0};
  m_partial = m_destination;
  m_partial += L"." + std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(++counter) + L".partial";
}

void DirectDownload::Start(Callbacks callbacks)
{
  m_callbacks = std::move(callbacks);
  std::thread{[self = shared_from_this()] { self->Run(); }}.detach();
}

void DirectDownload::Pause()
{
  {
    std::lock_guard lock{m_mutex};
    m_paused = true;
  }
  m_changed.notify_all();
}

void DirectDownload::Resume()
{
  {
    std::lock_guard lock{m_mutex};
    m_paused = false;
  }
  m_changed.notify_all();
}

void DirectDownload::Stop()
{
  {
    std::lock_guard lock{m_mutex};
    m_stopped = true;
  }
  m_changed.notify_all();
}

bool DirectDownload::Interrupted() const noexcept
{
  return m_paused || m_stopped;
}

void DirectDownload::Log(std::string const &message) const noexcept
{
  if (m_callbacks.log) {
    try {
      m_callbacks.log(message);
    } catch (...) {
    }
  }
}

void DirectDownload::Run() noexcept
{
  std::error_code ignored;
  std::filesystem::remove(m_partial, ignored);

  const auto finish = [this](Outcome outcome, std::string const &message, int32_t code) {
    if (outcome != Outcome::Completed) {
      std::error_code ignored;
      std::filesystem::remove(m_partial, ignored);
    }
    if (m_callbacks.done) {
      m_callbacks.done(outcome, message, code);
    }
  };

  uint64_t downloaded = 0;
  uint64_t total = 0;
  int attemptsWithoutProgress = 0;
  for (;;) {
    {
      std::unique_lock lock{m_mutex};
      m_changed.wait(lock, [this] { return !m_paused || m_stopped; });
    }
    if (m_stopped) {
      finish(Outcome::Stopped, "The download was stopped", 0);
      return;
    }

    const auto before = downloaded;
    std::string message;
    int32_t code = 0;
    const auto attempt = Transfer(downloaded, total, message, code);
    switch (attempt) {
      case Attempt::Completed: {
        // The destination may be briefly held by a scanner; it is ours to replace.
        BOOL moved = FALSE;
        for (int tries = 0; tries < 20 && !moved; ++tries) {
          moved = ::MoveFileExW(
              m_partial.c_str(), m_destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
          if (!moved) {
            ::Sleep(100);
          }
        }
        if (!moved) {
          const auto error = ::GetLastError();
          finish(Outcome::Failed, "Could not put the download in place: " + WinHttpMessage(error),
              static_cast<int32_t>(HRESULT_FROM_WIN32(error)));
          return;
        }
        finish(Outcome::Completed, {}, 0);
        return;
      }
      case Attempt::Interrupted:
        continue;
      case Attempt::Failed:
        finish(Outcome::Failed, message, code);
        return;
      case Attempt::Retry: {
        attemptsWithoutProgress = downloaded > before ? 1 : attemptsWithoutProgress + 1;
        if (attemptsWithoutProgress >= MaxAttemptsWithoutProgress) {
          finish(Outcome::Failed, message, code);
          return;
        }
        Log("retrying after: " + message);
        std::unique_lock lock{m_mutex};
        m_changed.wait_for(lock, RetryDelay, [this] { return static_cast<bool>(m_stopped); });
        continue;
      }
    }
  }
}

DirectDownload::Attempt DirectDownload::Transfer(
    uint64_t &downloaded, uint64_t &total, std::string &message, int32_t &code) noexcept
{
  const auto networkFailure = [&](DWORD error) {
    message = WinHttpMessage(error);
    code = static_cast<int32_t>(HRESULT_FROM_WIN32(error));
    return IsPermanent(error) ? Attempt::Failed : Attempt::Retry;
  };

  try {
    std::error_code sizeError;
    const auto existing = std::filesystem::file_size(m_partial, sizeError);
    uint64_t offset = sizeError ? 0 : existing;

    InternetHandle session{::WinHttpOpen(
        L"Layla", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session) {
      return networkFailure(::GetLastError());
    }
    ::WinHttpSetTimeouts(session.handle, TimeoutMilliseconds, TimeoutMilliseconds, TimeoutMilliseconds,
        TimeoutMilliseconds);

    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!::WinHttpCrackUrl(m_url.c_str(), 0, 0, &parts)) {
      return networkFailure(::GetLastError());
    }
    if (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) {
      return networkFailure(ERROR_WINHTTP_UNRECOGNIZED_SCHEME);
    }
    const std::wstring host{parts.lpszHostName, parts.dwHostNameLength};
    std::wstring path{parts.lpszUrlPath, parts.dwUrlPathLength};
    path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    if (path.empty()) {
      path = L"/";
    }

    InternetHandle connection{::WinHttpConnect(session.handle, host.c_str(), parts.nPort, 0)};
    if (!connection) {
      return networkFailure(::GetLastError());
    }
    InternetHandle request{::WinHttpOpenRequest(connection.handle, L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_REFRESH | (parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0))};
    if (!request) {
      return networkFailure(::GetLastError());
    }

    auto headers = m_headers;
    if (offset > 0) {
      headers += L"Range: bytes=" + std::to_wstring(offset) + L"-\r\n";
    }
    if (!::WinHttpSendRequest(request.handle, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            headers.empty() ? 0 : static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !::WinHttpReceiveResponse(request.handle, nullptr)) {
      return networkFailure(::GetLastError());
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    ::WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);

    if (status == 416 && offset > 0) {
      // The partial file no longer matches what the server has. Start over.
      std::error_code ignored;
      std::filesystem::remove(m_partial, ignored);
      downloaded = 0;
      message = "The server rejected the resume request (HTTP 416)";
      code = HttpErrorBase + 416;
      return Attempt::Retry;
    }
    if (status != 200 && status != 206) {
      const auto text = Narrow(QueryString(request.handle, WINHTTP_QUERY_STATUS_TEXT));
      message = (text.empty() ? std::string{"HTTP error"} : text) + " (" + std::to_string(status) + ").";
      code = HttpErrorBase + static_cast<int32_t>(status);
      return IsRetryableStatus(status) ? Attempt::Retry : Attempt::Failed;
    }
    // A server that ignores Range sends the whole body again.
    if (status == 200) {
      offset = 0;
    }

    uint64_t length = 0;
    DWORD lengthSize = sizeof(length);
    const bool lengthKnown = ::WinHttpQueryHeaders(request.handle,
        WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER64, WINHTTP_HEADER_NAME_BY_INDEX, &length,
        &lengthSize, WINHTTP_NO_HEADER_INDEX);
    total = lengthKnown ? offset + length : 0;
    downloaded = offset;
    if (offset > 0) {
      Log("resuming at byte " + std::to_string(offset));
    }

    if (!m_begun) {
      m_begun = true;
      if (m_callbacks.begin) {
        m_callbacks.begin(total);
      }
    }

    std::ofstream file{m_partial, std::ios::binary | (offset > 0 ? std::ios::app : std::ios::trunc)};
    if (!file) {
      message = "Could not create " + Narrow(m_partial.wstring());
      code = static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_CANNOT_MAKE));
      return Attempt::Failed;
    }

    std::vector<char> buffer(ReadBufferSize);
    for (;;) {
      if (Interrupted()) {
        return Attempt::Interrupted;
      }
      DWORD read = 0;
      if (!::WinHttpReadData(request.handle, buffer.data(), ReadBufferSize, &read)) {
        file.flush();
        return networkFailure(::GetLastError());
      }
      if (read == 0) {
        break;
      }
      file.write(buffer.data(), read);
      if (!file) {
        message = "Could not write to " + Narrow(m_partial.wstring()) + ". Is the disk full?";
        code = static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_WRITE_FAULT));
        return Attempt::Failed;
      }
      downloaded += read;
      if (m_callbacks.progress) {
        m_callbacks.progress(downloaded, total);
      }
    }
    file.close();
    if (!file) {
      message = "Could not finish writing " + Narrow(m_partial.wstring()) + ". Is the disk full?";
      code = static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_WRITE_FAULT));
      return Attempt::Failed;
    }

    if (total > 0 && downloaded < total) {
      message = "The connection closed after " + std::to_string(downloaded) + " of " + std::to_string(total) +
          " bytes";
      code = static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_WINHTTP_CONNECTION_ERROR));
      return Attempt::Retry;
    }
    return Attempt::Completed;
  } catch (std::exception const &error) {
    message = std::string{"The download failed: "} + error.what();
    code = E_FAIL;
    return Attempt::Failed;
  } catch (...) {
    message = "The download failed";
    code = E_FAIL;
    return Attempt::Failed;
  }
}

} // namespace winrt::BackgroundDownloaderWindows
