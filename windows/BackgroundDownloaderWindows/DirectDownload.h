#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace winrt::BackgroundDownloaderWindows
{

// An in-process HTTP download, used when BITS will not run a job at all.
//
// BITS applies the owner package's background-access settings to every job a packaged app creates,
// and it does not count a full-trust desktop app as being in the foreground. With Layla's
// "Background apps permissions" at Never -- or a policy, energy saver or Game Mode that blocks
// background work -- a job never transfers: BITS holds it with BG_E_BLOCKED_BY_*_POLICY until the
// no-progress timeout fails it. The user is sitting in front of the app waiting, so the module moves
// such a job here instead. It runs only while the app does: nothing outlives the process.
//
// Bytes go to a partial file beside the destination and are moved onto it only when the whole body
// arrived, so the destination never exists half-written (the download manager installs whatever
// staged archive it finds). Pause keeps the partial file and Resume continues it with a Range
// request; a server that ignores Range restarts from zero.
//
// No React or BITS types here, so a console harness can drive it on its own.
class DirectDownload : public std::enable_shared_from_this<DirectDownload>
{
 public:
  enum class Outcome
  {
    Completed,
    Failed,
    Stopped,
  };

  struct Callbacks
  {
    // The response headers arrived; total is 0 when the server did not say.
    std::function<void(uint64_t total)> begin;
    std::function<void(uint64_t downloaded, uint64_t total)> progress;
    // Called exactly once, from the transfer's own thread. code is an HRESULT in BITS's spelling:
    // BG_E_HTTP_ERROR_xxx (0x80190000 + status) for an HTTP status, HRESULT_FROM_WIN32 for WinHTTP.
    std::function<void(Outcome outcome, std::string const &message, int32_t code)> done;
    std::function<void(std::string const &message)> log;
  };

  // headers are "Name: value\r\n" lines, as BITS's SetCustomHeaders takes them.
  DirectDownload(std::wstring url, std::wstring headers, std::filesystem::path destination);

  // Starts the transfer thread. Call once.
  void Start(Callbacks callbacks);
  void Pause();
  void Resume();
  // Ends the transfer and removes the partial file. done() then reports Stopped.
  void Stop();

  std::filesystem::path const &PartialPath() const noexcept
  {
    return m_partial;
  }

 private:
  enum class Attempt
  {
    Completed,
    Interrupted, // paused or stopped
    Retry,       // a network error worth another go
    Failed,
  };

  void Run() noexcept;
  Attempt Transfer(uint64_t &downloaded, uint64_t &total, std::string &message, int32_t &code) noexcept;
  bool Interrupted() const noexcept;
  void Log(std::string const &message) const noexcept;

  std::wstring m_url;
  std::wstring m_headers;
  std::filesystem::path m_destination;
  std::filesystem::path m_partial;
  Callbacks m_callbacks;

  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::atomic<bool> m_paused{false};
  std::atomic<bool> m_stopped{false};
  bool m_begun{false};
};

} // namespace winrt::BackgroundDownloaderWindows
