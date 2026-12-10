#include "pch.h"

#include "BackgroundDownloaderWindows.h"
#include "DirectDownload.h"

#include <bits.h>
#include <bits5_0.h>
#include <winrt/Windows.Storage.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace winrt::BackgroundDownloaderWindows
{

// The task states the package's JS would compare against. It cannot: RNW's module object is a JSI
// host object, which surfaces no constants, and the package's fallback path
// (Object.assign(module, module.getConstants())) throws against it. These are still the states this
// module tracks, and they are reported, but JS leaves every task at its own 'PENDING' -- which the
// app's download manager treats as "in flight", driving the job from the events instead. See the
// README.
constexpr int32_t StateRunning = 0;
constexpr int32_t StateSuspended = 1;
constexpr int32_t StateCanceling = 2;
constexpr int32_t StateCompleted = 3;

// Event names on RCTDeviceEventEmitter, which is what NativeEventEmitter listens on outside iOS.
constexpr wchar_t BeginEvent[] = L"downloadBegin";
constexpr wchar_t ProgressEvent[] = L"downloadProgress";
constexpr wchar_t CompleteEvent[] = L"downloadComplete";
constexpr wchar_t FailedEvent[] = L"downloadFailed";

// The JS default is one event per second; it also refuses anything below 250 ms.
constexpr uint32_t DefaultProgressInterval = 1000;
constexpr uint32_t MinProgressInterval = 250;

// How often the worker asks BITS where each job is. BITS has a callback interface, but polling one
// thread is simpler and cannot drop a notification.
constexpr DWORD PollInterval = 400;

// BITS defaults to retrying for 14 days with ten minutes between attempts. These are
// user-initiated downloads: recover from brief outages, then report the actual error.
constexpr ULONG RetryDelaySeconds = 60;
constexpr ULONG NoProgressTimeoutSeconds = 300;

struct Task
{
  std::string id;
  std::string url;
  std::string metadata;
  // The destination exactly as JavaScript spelled it, which is what the complete event reports
  // back, plus the same path in Windows form for the file work.
  std::string destinationAsGiven;
  std::filesystem::path destination;
  GUID jobId{};
  winrt::com_ptr<IBackgroundCopyJob> job;
  uint64_t bytesDownloaded{0};
  uint64_t bytesTotal{0};
  int32_t state{StateRunning};
  int32_t errorCode{0};
  bool beginEmitted{false};
  // Set by stopTask: a cancelled transfer must not be reported to JS as a failure.
  bool stopped{false};
  uint32_t progressInterval{DefaultProgressInterval};
  uint64_t progressMinBytes{0};
  std::chrono::steady_clock::time_point lastProgressAt{};
  uint64_t lastProgressBytes{0};
  HRESULT lastTransientError{S_OK};
  // Set once BITS refused to run the job on policy grounds and the transfer moved in-process. A
  // direct task has no BITS job, so the poll loop leaves it alone; its own thread reports events.
  std::shared_ptr<DirectDownload> direct;
};

// One per process, not per module instance: a JS reload builds a new module but must not lose or
// duplicate transfers. Initialize() points it at the current context.
struct Downloader
{
  std::recursive_mutex mutex;
  React::ReactContext context{nullptr};
  std::map<std::string, std::shared_ptr<Task>> tasks;
  bool logsEnabled{true};

  // Everything that touches BITS runs on one worker thread, which owns the COM apartment and the
  // copy manager; the module's methods only post work to it.
  std::thread worker;
  winrt::handle wake{::CreateEventW(nullptr, FALSE, FALSE, nullptr)};
  std::vector<std::function<void(IBackgroundCopyManager *)>> queue;
  bool started{false};
  bool stopping{false};
  bool restored{false};
};

namespace {

std::filesystem::path LocalFolderPath();

// setConfig({isLogsEnabled}) turns this on. A packaged app has no console and its debug output is
// invisible without a debugger attached, so each line also goes to
// LocalState\background-downloads.log -- usually the only record of why a download failed.
void Log(std::shared_ptr<Downloader> const &downloader, std::string const &message) noexcept
{
  bool enabled = false;
  {
    std::lock_guard lock{downloader->mutex};
    enabled = downloader->logsEnabled;
  }
  if (!enabled) {
    return;
  }
  ::OutputDebugStringA(("[RNBackgroundDownloader] " + message + "\n").c_str());
  try {
    SYSTEMTIME now{};
    ::GetLocalTime(&now);
    char when[32]{};
    ::sprintf_s(when, "%02u:%02u:%02u ", now.wHour, now.wMinute, now.wSecond);
    std::ofstream file{LocalFolderPath() / L"background-downloads.log", std::ios::binary | std::ios::app};
    file << when << message << "\r\n";
  } catch (...) {
  }
}

std::filesystem::path LocalFolderPath()
{
  try {
    return std::filesystem::path{std::wstring{winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path()}};
  } catch (...) {
    // No package identity: %LOCALAPPDATA%\<executable name>\LocalState, as react-native-fs.
    wchar_t buffer[MAX_PATH]{};
    const auto length = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, ARRAYSIZE(buffer));
    if (length == 0 || length >= ARRAYSIZE(buffer)) return std::filesystem::temp_directory_path();
    wchar_t executable[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, executable, MAX_PATH);
    const auto folder = std::filesystem::path{buffer} / std::filesystem::path{executable}.stem() / L"LocalState";
    std::error_code ignored;
    std::filesystem::create_directories(folder, ignored);
    return folder;
  }
}

// JS strings are UTF-8; std::filesystem::path must be told that, or a non-ASCII model folder is
// decoded with the active code page.
std::filesystem::path ToPath(std::string const &utf8)
{
  std::filesystem::path path{std::u8string{utf8.begin(), utf8.end()}};
  path.make_preferred();
  return path;
}

React::JSValue const *Find(React::JSValueObject const &object, char const *key) noexcept
{
  const auto entry = object.find(key);
  return entry == object.end() ? nullptr : &entry->second;
}

std::string StringField(React::JSValueObject const &object, char const *key, std::string fallback = {}) noexcept
{
  const auto value = Find(object, key);
  return value == nullptr || value->Type() == React::JSValueType::Null ? std::move(fallback) : value->AsString();
}

double NumberField(React::JSValueObject const &object, char const *key, double fallback) noexcept
{
  const auto value = Find(object, key);
  if (value == nullptr || value->Type() == React::JSValueType::Null || value->Type() == React::JSValueType::String) {
    return fallback;
  }
  return value->AsDouble();
}

bool BoolField(React::JSValueObject const &object, char const *key, bool fallback) noexcept
{
  const auto value = Find(object, key);
  return value == nullptr || value->Type() == React::JSValueType::Null ? fallback : value->AsBoolean();
}

void Emit(std::shared_ptr<Downloader> const &downloader, std::wstring_view event, React::JSValueObject &&payload) noexcept
{
  React::ReactContext context{nullptr};
  {
    std::lock_guard lock{downloader->mutex};
    context = downloader->context;
  }
  if (context == nullptr) {
    return;
  }
  context.EmitJSEvent(L"RCTDeviceEventEmitter", event, std::move(payload));
}

// The progress event carries an array of updates, because the mobile modules batch them.
void EmitProgress(std::shared_ptr<Downloader> const &downloader, std::shared_ptr<Task> const &task) noexcept
{
  React::ReactContext context{nullptr};
  {
    std::lock_guard lock{downloader->mutex};
    context = downloader->context;
  }
  if (context == nullptr) {
    return;
  }
  React::JSValueArray updates;
  updates.push_back(React::JSValueObject{
      {"id", task->id},
      {"bytesDownloaded", static_cast<double>(task->bytesDownloaded)},
      {"bytesTotal", static_cast<double>(task->bytesTotal)},
  });
  context.EmitJSEvent(L"RCTDeviceEventEmitter", ProgressEvent, std::move(updates));
}

std::string Narrow(std::wstring_view text) noexcept
{
  return winrt::to_string(text);
}

std::string HResultMessage(HRESULT result) noexcept
{
  winrt::hresult_error error{result};
  return Narrow(error.message());
}

std::string HResultCode(HRESULT result) noexcept
{
  char code[11]{};
  ::sprintf_s(code, "0x%08lX", static_cast<unsigned long>(result));
  return code;
}

void ConfigureRetries(IBackgroundCopyJob *job)
{
  winrt::check_hresult(job->SetMinimumRetryDelay(RetryDelaySeconds));
  winrt::check_hresult(job->SetNoProgressTimeout(NoProgressTimeoutSeconds));
}

// Our own jobs are recognised by a marker in the job's description, which also carries everything
// BITS does not store for us: the JS task id, the destination as JavaScript spelled it, and the
// metadata. BITS caps the description at 1024 characters, so metadata is dropped rather than
// truncated when it does not fit (the app keeps its own copy and never reads this one back).
constexpr wchar_t DescriptionMarker[] = L"layla-download\n";
constexpr size_t DescriptionLimit = 1000;

std::wstring BuildDescription(Task const &task)
{
  auto description = std::wstring{DescriptionMarker} + winrt::to_hstring(task.id).c_str() + L"\n" +
      winrt::to_hstring(task.destinationAsGiven).c_str() + L"\n";
  const auto metadata = std::wstring{winrt::to_hstring(task.metadata).c_str()};
  if (description.size() + metadata.size() <= DescriptionLimit) {
    description += metadata;
  }
  return description;
}

// Returns false when the description is not one of ours.
bool ParseDescription(std::wstring const &description, Task &task)
{
  const std::wstring marker{DescriptionMarker};
  if (description.compare(0, marker.size(), marker) != 0) {
    return false;
  }
  auto rest = description.substr(marker.size());
  const auto firstBreak = rest.find(L'\n');
  if (firstBreak == std::wstring::npos) {
    return false;
  }
  task.id = Narrow(rest.substr(0, firstBreak));
  rest = rest.substr(firstBreak + 1);
  const auto secondBreak = rest.find(L'\n');
  if (secondBreak == std::wstring::npos) {
    return false;
  }
  task.destinationAsGiven = Narrow(rest.substr(0, secondBreak));
  task.destination = ToPath(task.destinationAsGiven);
  task.metadata = Narrow(rest.substr(secondBreak + 1));
  return !task.id.empty();
}

void Forget(std::shared_ptr<Downloader> const &downloader, std::string const &id) noexcept
{
  std::lock_guard lock{downloader->mutex};
  downloader->tasks.erase(id);
}

// BITS puts a zero-length placeholder at the destination as soon as the file is added, and a
// cancelled job does not always take it away in time. The app's download manager installs any
// staged archive it finds, so an empty leftover would be installed as a finished model.
void RemoveDestination(std::shared_ptr<Task> const &task) noexcept
{
  if (task->destination.empty()) {
    return;
  }
  for (int attempt = 1; attempt <= 10; ++attempt) {
    std::error_code error;
    if (!std::filesystem::exists(task->destination, error) || std::filesystem::remove(task->destination, error)) {
      return;
    }
    ::Sleep(50);
  }
}

void ReportFailure(std::shared_ptr<Downloader> const &downloader, std::shared_ptr<Task> const &task,
    std::string const &message, int32_t code) noexcept
{
  Log(downloader, "failed " + task->id + ": " + message);
  RemoveDestination(task);
  Forget(downloader, task->id);
  Emit(downloader, FailedEvent,
      React::JSValueObject{
          {"id", task->id},
          {"error", message},
          {"errorCode", static_cast<double>(code)},
      });
}

void ReportComplete(std::shared_ptr<Downloader> const &downloader, std::shared_ptr<Task> const &task) noexcept
{
  Log(downloader, "completed " + task->id);
  Forget(downloader, task->id);
  Emit(downloader, CompleteEvent,
      React::JSValueObject{
          {"id", task->id},
          {"location", task->destinationAsGiven},
          {"bytesDownloaded", static_cast<double>(task->bytesDownloaded)},
          {"bytesTotal", static_cast<double>(task->bytesTotal)},
      });
}

std::string JobErrorDetail(winrt::com_ptr<IBackgroundCopyJob> const &job, HRESULT &code) noexcept
{
  winrt::com_ptr<IBackgroundCopyError> error;
  if (FAILED(job->GetError(error.put())) || error == nullptr) {
    code = E_FAIL;
    return "The transfer failed";
  }
  BG_ERROR_CONTEXT context{};
  HRESULT jobResult = E_FAIL;
  error->GetError(&context, &jobResult);
  code = jobResult;

  std::string detail;
  // BITS may not have resources for the user's exact locale (e.g. en-GB). Generic
  // HRESULT formatting cannot resolve BITS messages, so retry with its en-US resources.
  const LANGID languages[]{::GetUserDefaultUILanguage(), MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US)};
  for (const auto language : languages) {
    wchar_t *description = nullptr;
    const auto described = error->GetErrorDescription(language, &description);
    if (SUCCEEDED(described) && description != nullptr) {
      detail = Narrow(description);
    }
    ::CoTaskMemFree(description);
    if (!detail.empty()) {
      break;
    }
  }
  if (detail.empty()) {
    detail = HResultMessage(jobResult);
  }
  // Trailing newlines are normal in BITS descriptions and read badly in a JS error.
  while (!detail.empty() && (detail.back() == '\n' || detail.back() == '\r')) {
    detail.pop_back();
  }
  return detail + " (BITS " + HResultCode(code) + ", context " + std::to_string(context) + ")";
}

// Emits the begin event once and progress at the task's interval, from the byte counts already on
// the task.
void ReportRunning(std::shared_ptr<Downloader> const &downloader, std::shared_ptr<Task> const &task) noexcept
{
  bool emitBegin = false;
  bool emitProgress = false;
  {
    std::lock_guard lock{downloader->mutex};
    // A direct transfer can still deliver a read after a pause; the pause wins.
    if (task->direct == nullptr) {
      task->state = StateRunning;
    }
    if (!task->beginEmitted) {
      task->beginEmitted = true;
      emitBegin = true;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto interval = std::chrono::milliseconds{std::max(task->progressInterval, MinProgressInterval)};
    emitProgress = now - task->lastProgressAt >= interval ||
        (task->progressMinBytes > 0 && task->bytesDownloaded - task->lastProgressBytes >= task->progressMinBytes);
    if (emitProgress) {
      task->lastProgressAt = now;
      task->lastProgressBytes = task->bytesDownloaded;
    }
  }
  if (emitBegin) {
    Emit(downloader, BeginEvent,
        React::JSValueObject{
            {"id", task->id},
            {"expectedBytes", static_cast<double>(task->bytesTotal)},
            // BITS does not hand back the response headers; the package only forwards these to a
            // begin handler, and the app does not read them.
            {"headers", React::JSValueObject{}},
        });
  }
  if (emitProgress) {
    EmitProgress(downloader, task);
  }
}

// The job's error code, or S_OK when it has none.
HRESULT JobErrorCode(winrt::com_ptr<IBackgroundCopyJob> const &job) noexcept
{
  winrt::com_ptr<IBackgroundCopyError> error;
  if (FAILED(job->GetError(error.put())) || error == nullptr) {
    return S_OK;
  }
  BG_ERROR_CONTEXT context{};
  HRESULT code = S_OK;
  error->GetError(&context, &code);
  return code;
}

// BITS applies the owner package's background-access settings to every job a packaged app creates
// and does not count a full-trust desktop app as foreground, so these hold a job at zero bytes even
// while the user watches the app. They are about the machine's policy, not the server or the
// network, and an in-process download is not subject to any of them. Spelled out because older SDK
// headers lack some of them.
bool IsBlockedByPolicy(HRESULT code) noexcept
{
  switch (static_cast<uint32_t>(code)) {
    case 0x8020003E: // BG_E_BLOCKED_BY_POLICY (Group Policy)
    case 0x80200067: // BG_E_BLOCKED_BY_BATTERY_POLICY
    case 0x80200068: // BG_E_BLOCKED_BY_BATTERY_SAVER
    case 0x8020006E: // BG_E_BLOCKED_BY_BACKGROUND_ACCESS_POLICY ("Background apps permissions")
    case 0x8020006F: // BG_E_BLOCKED_BY_GAME_MODE
    case 0x80200070: // BG_E_BLOCKED_BY_SYSTEM_POLICY
      return true;
    default:
      return false;
  }
}

// The URL a job downloads. A job re-adopted from an earlier run has no JS options to read it from.
std::wstring JobUrl(winrt::com_ptr<IBackgroundCopyJob> const &job)
{
  winrt::com_ptr<IEnumBackgroundCopyFiles> files;
  winrt::check_hresult(job->EnumFiles(files.put()));
  winrt::com_ptr<IBackgroundCopyFile> file;
  ULONG fetched = 0;
  if (files->Next(1, file.put(), &fetched) != S_OK || fetched == 0) {
    return {};
  }
  wchar_t *remote = nullptr;
  winrt::check_hresult(file->GetRemoteName(&remote));
  std::wstring url{remote == nullptr ? L"" : remote};
  ::CoTaskMemFree(remote);
  return url;
}

std::wstring JobHeaders(winrt::com_ptr<IBackgroundCopyJob> const &job) noexcept
{
  const auto options = job.try_as<IBackgroundCopyJobHttpOptions>();
  if (options == nullptr) {
    return {};
  }
  wchar_t *headers = nullptr;
  if (FAILED(options->GetCustomHeaders(&headers)) || headers == nullptr) {
    return {};
  }
  std::wstring lines{headers};
  ::CoTaskMemFree(headers);
  if (!lines.empty() && lines.back() != L'\n') {
    lines += L"\r\n";
  }
  return lines;
}

// Moves a job BITS will not run into an in-process download. Runs on the worker thread.
void SwitchToDirect(std::shared_ptr<Downloader> const &downloader, std::shared_ptr<Task> const &task,
    std::string const &reason, HRESULT code)
{
  auto url = task->url.empty() ? JobUrl(task->job) : std::wstring{winrt::to_hstring(task->url).c_str()};
  const auto headers = JobHeaders(task->job);
  if (url.empty()) {
    task->job->Cancel();
    ReportFailure(downloader, task, reason, static_cast<int32_t>(code));
    return;
  }
  Log(downloader, "BITS will not run " + task->id + ": " + reason + ". Downloading in the app instead.");

  task->job->Cancel();
  // BITS's zero-length placeholder; the direct transfer writes beside it.
  RemoveDestination(task);
  auto direct = std::make_shared<DirectDownload>(std::move(url), headers, task->destination);
  {
    std::lock_guard lock{downloader->mutex};
    task->job = nullptr;
    task->direct = direct;
    task->state = StateRunning;
  }

  // Each callback first checks that the task was not stopped or replaced meanwhile: those have
  // already been settled with JS.
  const auto live = [downloader, task] {
    std::lock_guard lock{downloader->mutex};
    return !task->stopped;
  };
  DirectDownload::Callbacks callbacks;
  callbacks.begin = [downloader, task, live](uint64_t total) {
    if (!live()) {
      return;
    }
    {
      std::lock_guard lock{downloader->mutex};
      task->bytesTotal = total;
    }
    ReportRunning(downloader, task);
  };
  callbacks.progress = [downloader, task, live](uint64_t downloaded, uint64_t total) {
    if (!live()) {
      return;
    }
    {
      std::lock_guard lock{downloader->mutex};
      task->bytesDownloaded = downloaded;
      task->bytesTotal = total;
    }
    ReportRunning(downloader, task);
  };
  callbacks.done = [downloader, task, live](DirectDownload::Outcome outcome, std::string const &message, int32_t code) {
    if (!live() || outcome == DirectDownload::Outcome::Stopped) {
      return;
    }
    if (outcome == DirectDownload::Outcome::Failed) {
      ReportFailure(downloader, task, message, code);
      return;
    }
    {
      std::lock_guard lock{downloader->mutex};
      task->state = StateCompleted;
      if (task->bytesTotal == 0) {
        task->bytesTotal = task->bytesDownloaded;
      }
    }
    ReportComplete(downloader, task);
  };
  callbacks.log = [downloader, id = task->id](std::string const &message) {
    Log(downloader, "direct " + id + ": " + message);
  };
  direct->Start(std::move(callbacks));
}

// Looks at one job and turns its state into the events the package expects.
void PollTask(std::shared_ptr<Downloader> const &downloader, std::shared_ptr<Task> const &task) noexcept
{
  BG_JOB_STATE state{};
  if (FAILED(task->job->GetState(&state))) {
    return;
  }

  BG_JOB_PROGRESS progress{};
  if (SUCCEEDED(task->job->GetProgress(&progress))) {
    std::lock_guard lock{downloader->mutex};
    task->bytesDownloaded = progress.BytesTransferred == BG_SIZE_UNKNOWN ? 0 : progress.BytesTransferred;
    task->bytesTotal = progress.BytesTotal == BG_SIZE_UNKNOWN ? 0 : progress.BytesTotal;
  }

  if (state != BG_JOB_STATE_TRANSIENT_ERROR) {
    task->lastTransientError = S_OK;
  }

  // A job that BITS holds back on policy grounds would sit at zero bytes until the no-progress
  // timeout failed it. Depending on the build it shows as queued, transient error or error.
  if (state == BG_JOB_STATE_QUEUED || state == BG_JOB_STATE_TRANSIENT_ERROR || state == BG_JOB_STATE_ERROR) {
    if (const auto code = JobErrorCode(task->job); IsBlockedByPolicy(code)) {
      HRESULT described = code;
      const auto detail = JobErrorDetail(task->job, described);
      try {
        SwitchToDirect(downloader, task, detail, code);
      } catch (winrt::hresult_error const &error) {
        task->job->Cancel();
        ReportFailure(downloader, task, detail + "; the in-app download could not start: " + HResultMessage(error.code()),
            static_cast<int32_t>(code));
      } catch (...) {
        task->job->Cancel();
        ReportFailure(downloader, task, detail, static_cast<int32_t>(code));
      }
      return;
    }
  }

  switch (state) {
    case BG_JOB_STATE_TRANSFERRED: {
      // BITS downloads into a temporary file of its own and only puts the bytes at the destination
      // when the job is completed, so the destination never exists half-written -- which is what
      // the app's download manager assumes when it finds a staged archive.
      const auto completed = task->job->Complete();
      if (FAILED(completed) && completed != BG_S_UNABLE_TO_DELETE_FILES) {
        ReportFailure(downloader, task, "Could not finish the download: " + HResultMessage(completed),
            static_cast<int32_t>(completed));
        return;
      }
      {
        std::lock_guard lock{downloader->mutex};
        task->state = StateCompleted;
        if (task->bytesTotal == 0) {
          task->bytesTotal = task->bytesDownloaded;
        }
      }
      ReportComplete(downloader, task);
      return;
    }
    case BG_JOB_STATE_ERROR: {
      HRESULT code = E_FAIL;
      const auto detail = JobErrorDetail(task->job, code);
      task->job->Cancel();
      ReportFailure(downloader, task, detail, static_cast<int32_t>(code));
      return;
    }
    case BG_JOB_STATE_CANCELLED:
    case BG_JOB_STATE_ACKNOWLEDGED: {
      if (!task->stopped) {
        ReportFailure(downloader, task, "The download was cancelled", -1);
      } else {
        Forget(downloader, task->id);
      }
      return;
    }
    case BG_JOB_STATE_SUSPENDED: {
      std::lock_guard lock{downloader->mutex};
      task->state = StateSuspended;
      return;
    }
    case BG_JOB_STATE_TRANSIENT_ERROR: {
      // BITS retries until NoProgressTimeoutSeconds elapses, then reports ERROR.
      // Do not claim that a queued/failed connection has begun transferring, or
      // flood the log and JS with identical zero-byte updates every poll.
      HRESULT code = E_FAIL;
      const auto detail = JobErrorDetail(task->job, code);
      if (code != task->lastTransientError) {
        Log(downloader, "waiting to retry " + task->id + ": " + detail);
        task->lastTransientError = code;
      }
      return;
    }
    case BG_JOB_STATE_QUEUED:
    case BG_JOB_STATE_CONNECTING:
      return;
    default:
      break;
  }

  ReportRunning(downloader, task);
}

void Poll(std::shared_ptr<Downloader> const &downloader) noexcept
{
  std::vector<std::shared_ptr<Task>> active;
  {
    std::lock_guard lock{downloader->mutex};
    for (auto const &[id, task] : downloader->tasks) {
      if (task->job != nullptr) {
        active.push_back(task);
      }
    }
  }
  for (auto const &task : active) {
    try {
      PollTask(downloader, task);
    } catch (...) {
      Log(downloader, "poll failed for " + task->id);
    }
  }
}

// Adopts the jobs BITS still has from a previous run of the app. BITS keeps transferring them while
// the app is gone, so this is where a download that continued (or finished) without us is picked
// back up.
void Restore(std::shared_ptr<Downloader> const &downloader, IBackgroundCopyManager *manager) noexcept
{
  winrt::com_ptr<IEnumBackgroundCopyJobs> jobs;
  const auto enumerated = manager->EnumJobs(0, jobs.put());
  if (FAILED(enumerated) || jobs == nullptr) {
    Log(downloader, "EnumJobs failed: " + HResultMessage(enumerated));
    return;
  }
  ULONG total = 0;
  jobs->GetCount(&total);
  Log(downloader, "restore: " + std::to_string(total) + " BITS job(s) for this user");
  for (;;) {
    winrt::com_ptr<IBackgroundCopyJob> job;
    ULONG fetched = 0;
    if (jobs->Next(1, job.put(), &fetched) != S_OK || fetched == 0) {
      break;
    }
    wchar_t *description = nullptr;
    if (FAILED(job->GetDescription(&description)) || description == nullptr) {
      Log(downloader, "restore: a job without a description");
      continue;
    }
    auto task = std::make_shared<Task>();
    const auto ours = ParseDescription(description, *task);
    const auto text = Narrow(description);
    ::CoTaskMemFree(description);
    if (!ours) {
      Log(downloader, "restore: skipping a job that is not ours: " + text.substr(0, 40));
      continue;
    }

    job->GetId(&task->jobId);
    task->job = job;
    // A re-adopted task is handed to JS with its byte counts, so no begin event is due.
    task->beginEmitted = true;

    BG_JOB_STATE state{};
    job->GetState(&state);
    BG_JOB_PROGRESS progress{};
    if (SUCCEEDED(job->GetProgress(&progress))) {
      task->bytesDownloaded = progress.BytesTransferred == BG_SIZE_UNKNOWN ? 0 : progress.BytesTransferred;
      task->bytesTotal = progress.BytesTotal == BG_SIZE_UNKNOWN ? 0 : progress.BytesTotal;
    }

    if (state == BG_JOB_STATE_TRANSFERRED) {
      // It finished while the app was closed. Put the file in place and do not report the task:
      // JS cannot be told "done" without the constants, and the download manager's own path for a
      // job with no native task and a staged archive present installs it.
      const auto completed = job->Complete();
      Log(downloader,
          SUCCEEDED(completed) || completed == BG_S_UNABLE_TO_DELETE_FILES
              ? "finished while closed: " + task->id
              : "could not finish " + task->id + ": " + HResultMessage(completed));
      continue;
    }
    if (state == BG_JOB_STATE_ACKNOWLEDGED || state == BG_JOB_STATE_CANCELLED) {
      continue;
    }
    task->state = state == BG_JOB_STATE_SUSPENDED ? StateSuspended : StateRunning;
    try {
      ConfigureRetries(job.get());
    } catch (winrt::hresult_error const &error) {
      job->Cancel();
      ReportFailure(downloader, task, "Could not configure transfer retries: " + HResultMessage(error.code()),
          static_cast<int32_t>(error.code()));
      continue;
    }
    {
      std::lock_guard lock{downloader->mutex};
      downloader->tasks[task->id] = task;
    }
    Log(downloader, "re-adopted " + task->id);
  }
}

void Start(std::shared_ptr<Downloader> const &downloader, IBackgroundCopyManager *manager,
    std::shared_ptr<Task> const &task, React::JSValueObject const &headers, bool allowMetered) noexcept
{
  try {
    std::error_code ignored;
    std::filesystem::create_directories(task->destination.parent_path(), ignored);
    // BITS refuses to complete onto a file that is already there.
    std::filesystem::remove(task->destination, ignored);

    winrt::com_ptr<IBackgroundCopyJob> job;
    GUID jobId{};
    auto result = manager->CreateJob(
        BuildDescription(*task).c_str(), BG_JOB_TYPE_DOWNLOAD, &jobId, job.put());
    if (FAILED(result)) {
      ReportFailure(downloader, task, "Could not create the transfer: " + HResultMessage(result),
          static_cast<int32_t>(result));
      return;
    }
    // CreateJob takes the description as the display name; the description itself has the room.
    job->SetDescription(BuildDescription(*task).c_str());

    result = job->AddFile(winrt::to_hstring(task->url).c_str(), task->destination.c_str());
    if (FAILED(result)) {
      job->Cancel();
      ReportFailure(
          downloader, task, "Could not add the file: " + HResultMessage(result), static_cast<int32_t>(result));
      return;
    }

    if (!headers.empty()) {
      if (const auto options = job.try_as<IBackgroundCopyJobHttpOptions>()) {
        std::wstring lines;
        for (auto const &[name, value] : headers) {
          if (value.Type() == React::JSValueType::Null) {
            continue;
          }
          lines += winrt::to_hstring(name).c_str();
          lines += L": ";
          lines += winrt::to_hstring(value.AsString()).c_str();
          lines += L"\r\n";
        }
        if (!lines.empty()) {
          options->SetCustomHeaders(lines.c_str());
        }
      }
    }

    // Model downloads are what the user is waiting for, so they get the network rather than BITS's
    // idle-bandwidth default.
    job->SetPriority(BG_JOB_PRIORITY_FOREGROUND);
    if (const auto costed = job.try_as<IBackgroundCopyJob5>()) {
      BITS_JOB_PROPERTY_VALUE cost{};
      cost.Dword = allowMetered ? BITS_COST_STATE_TRANSFER_ALWAYS : BITS_COST_STATE_TRANSFER_UNRESTRICTED;
      costed->SetProperty(BITS_JOB_PROPERTY_ID_COST_FLAGS, cost);
    }

    // Keep the job available to the exception handler if configuration fails.
    task->job = job;
    ConfigureRetries(job.get());
    task->jobId = jobId;
    {
      std::lock_guard lock{downloader->mutex};
      downloader->tasks[task->id] = task;
    }

    result = job->Resume();
    if (FAILED(result)) {
      job->Cancel();
      ReportFailure(
          downloader, task, "Could not start the transfer: " + HResultMessage(result), static_cast<int32_t>(result));
      return;
    }
    Log(downloader, "started " + task->id);
  } catch (winrt::hresult_error const &error) {
    if (task->job != nullptr) {
      task->job->Cancel();
    }
    ReportFailure(downloader, task, "Could not start the download: " + HResultMessage(error.code()),
        static_cast<int32_t>(error.code()));
  } catch (...) {
    if (task->job != nullptr) {
      task->job->Cancel();
    }
    ReportFailure(downloader, task, "Could not start the download", -1);
  }
}

void Post(std::shared_ptr<Downloader> const &downloader, std::function<void(IBackgroundCopyManager *)> work) noexcept
{
  {
    std::lock_guard lock{downloader->mutex};
    downloader->queue.push_back(std::move(work));
  }
  ::SetEvent(downloader->wake.get());
}

// Owns the COM apartment and the copy manager, runs everything posted to it, and polls the live
// jobs in between.
void WorkerLoop(std::shared_ptr<Downloader> downloader) noexcept
{
  const auto com = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  winrt::com_ptr<IBackgroundCopyManager> manager;
  const auto created = ::CoCreateInstance(
      __uuidof(BackgroundCopyManager), nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(manager.put()));
  Log(downloader,
      FAILED(created) ? "BITS is unavailable: " + HResultMessage(created) : std::string{"BITS manager ready"});

  for (;;) {
    ::WaitForSingleObject(downloader->wake.get(), PollInterval);

    std::vector<std::function<void(IBackgroundCopyManager *)>> work;
    bool stopping = false;
    {
      std::lock_guard lock{downloader->mutex};
      work.swap(downloader->queue);
      stopping = downloader->stopping;
    }
    for (auto const &item : work) {
      try {
        item(manager.get());
      } catch (...) {
        Log(downloader, "a queued operation failed");
      }
    }
    if (manager != nullptr) {
      Poll(downloader);
    }
    if (stopping) {
      break;
    }
  }

  manager = nullptr;
  if (SUCCEEDED(com)) {
    ::CoUninitialize();
  }
}

void EnsureWorker(std::shared_ptr<Downloader> const &downloader) noexcept
{
  std::lock_guard lock{downloader->mutex};
  if (downloader->started) {
    return;
  }
  downloader->started = true;
  downloader->worker = std::thread{WorkerLoop, downloader};
  downloader->worker.detach();
}

std::shared_ptr<Downloader> Instance() noexcept
{
  static std::shared_ptr<Downloader> instance = std::make_shared<Downloader>();
  return instance;
}

// RNW promises must be settled on the JS call invoker in this bridgeless host. A promise whose
// context died with a JS reload is dropped: there is no longer anything waiting for it.
template <class T>
struct Completion
{
  React::ReactContext context;
  std::shared_ptr<React::ReactPromise<T>> promise;

  Completion(React::ReactContext context, React::ReactPromise<T> &&result)
      : context{context}, promise{std::make_shared<React::ReactPromise<T>>(std::move(result))}
  {
  }

  void Resolve(T value) const noexcept
  {
    if (context == nullptr || context.CallInvoker() == nullptr) {
      return;
    }
    context.CallInvoker()->invokeAsync(
        [promise = promise, value = std::make_shared<T>(std::move(value))](facebook::jsi::Runtime &) {
          promise->Resolve(*value);
        });
  }
};

template <>
struct Completion<void>
{
  React::ReactContext context;
  std::shared_ptr<React::ReactPromise<void>> promise;

  Completion(React::ReactContext context, React::ReactPromise<void> &&result)
      : context{context}, promise{std::make_shared<React::ReactPromise<void>>(std::move(result))}
  {
  }

  void Resolve() const noexcept
  {
    if (context == nullptr || context.CallInvoker() == nullptr) {
      return;
    }
    context.CallInvoker()->invokeAsync([promise = promise](facebook::jsi::Runtime &) { promise->Resolve(); });
  }
};

std::shared_ptr<Task> FindTask(std::shared_ptr<Downloader> const &downloader, std::string const &id) noexcept
{
  std::lock_guard lock{downloader->mutex};
  const auto found = downloader->tasks.find(id);
  return found == downloader->tasks.end() ? nullptr : found->second;
}

} // namespace

void BackgroundDownloaderWindows::Initialize(React::ReactContext const &reactContext) noexcept
{
  m_downloader = Instance();
  {
    std::lock_guard lock{m_downloader->mutex};
    m_downloader->context = reactContext;
  }
  EnsureWorker(m_downloader);
}

void BackgroundDownloaderWindows::download(React::JSValueObject options) noexcept
{
  auto downloader = m_downloader;
  auto task = std::make_shared<Task>();
  React::JSValueObject headers;
  bool allowMetered = true;
  try {
    task->id = StringField(options, "id");
    task->url = StringField(options, "url");
    task->destinationAsGiven = StringField(options, "destination");
    task->metadata = StringField(options, "metadata");
    task->progressInterval = static_cast<uint32_t>(NumberField(options, "progressInterval", DefaultProgressInterval));
    task->progressMinBytes = static_cast<uint64_t>(NumberField(options, "progressMinBytes", 0));
    allowMetered = BoolField(options, "isAllowedOverMetered", true);
    if (const auto value = Find(options, "headers"); value != nullptr && value->Type() == React::JSValueType::Object) {
      headers = value->AsObject().Copy();
    }
    if (task->id.empty() || task->url.empty() || task->destinationAsGiven.empty()) {
      throw std::runtime_error("id, url and destination are required");
    }
    task->destination = ToPath(task->destinationAsGiven);
  } catch (...) {
    if (!task->id.empty()) {
      ReportFailure(downloader, task, "id, url and destination are required", -1);
    }
    return;
  }

  Log(downloader, "download " + task->id + " -> " + task->destinationAsGiven);
  Post(downloader,
      [downloader, task, headers = std::make_shared<React::JSValueObject>(std::move(headers)), allowMetered](
          IBackgroundCopyManager *manager) {
        if (manager == nullptr) {
          ReportFailure(downloader, task, "The Background Intelligent Transfer Service is unavailable", -1);
          return;
        }
        // Starting an id that is already running replaces it, as it does on mobile.
        if (const auto previous = FindTask(downloader, task->id); previous != nullptr) {
          {
            std::lock_guard lock{downloader->mutex};
            previous->stopped = true;
          }
          if (previous->job != nullptr) {
            previous->job->Cancel();
          }
          if (previous->direct != nullptr) {
            previous->direct->Stop();
          }
          Forget(downloader, previous->id);
        }
        Start(downloader, manager, task, *headers, allowMetered);
      });
}

void BackgroundDownloaderWindows::pauseTask(std::string id, React::ReactPromise<void> &&result) noexcept
{
  auto downloader = m_downloader;
  Completion<void> completion{downloader->context, std::move(result)};
  Post(downloader, [downloader, id, completion](IBackgroundCopyManager *) {
    if (const auto task = FindTask(downloader, id); task != nullptr) {
      if (task->job != nullptr) {
        task->job->Suspend();
      } else if (task->direct != nullptr) {
        task->direct->Pause();
      } else {
        return completion.Resolve();
      }
      std::lock_guard lock{downloader->mutex};
      task->state = StateSuspended;
    }
    completion.Resolve();
  });
}

void BackgroundDownloaderWindows::resumeTask(std::string id, React::ReactPromise<void> &&result) noexcept
{
  auto downloader = m_downloader;
  Completion<void> completion{downloader->context, std::move(result)};
  Post(downloader, [downloader, id, completion](IBackgroundCopyManager *) {
    if (const auto task = FindTask(downloader, id); task != nullptr) {
      if (task->job != nullptr) {
        task->job->Resume();
      } else if (task->direct != nullptr) {
        task->direct->Resume();
      } else {
        return completion.Resolve();
      }
      std::lock_guard lock{downloader->mutex};
      task->state = StateRunning;
    }
    completion.Resolve();
  });
}

void BackgroundDownloaderWindows::stopTask(std::string id, React::ReactPromise<void> &&result) noexcept
{
  auto downloader = m_downloader;
  Completion<void> completion{downloader->context, std::move(result)};
  Post(downloader, [downloader, id, completion](IBackgroundCopyManager *) {
    if (const auto task = FindTask(downloader, id); task != nullptr) {
      {
        std::lock_guard lock{downloader->mutex};
        task->stopped = true;
        task->state = StateCanceling;
      }
      if (task->job != nullptr) {
        // Cancel also deletes the partial file BITS was writing.
        task->job->Cancel();
      }
      if (task->direct != nullptr) {
        // Its thread removes its own partial file as it winds down.
        task->direct->Stop();
      }
      RemoveDestination(task);
      Forget(downloader, id);
      Log(downloader, "stopped " + id);
    }
    completion.Resolve();
  });
}

void BackgroundDownloaderWindows::updateTaskHeaders(
    std::string /*id*/, React::JSValueObject /*headers*/, React::ReactPromise<bool> &&result) noexcept
{
  // The package treats false as "not updated". Changing the headers of a job that is already
  // transferring is not worth the restart it would cost.
  Completion<bool> completion{m_downloader->context, std::move(result)};
  completion.Resolve(false);
}

void BackgroundDownloaderWindows::completeHandler(std::string /*jobId*/, React::ReactPromise<void> &&result) noexcept
{
  // iOS uses this to tell its background session the app is done with a download. There is nothing
  // to hand back on Windows.
  Completion<void> completion{m_downloader->context, std::move(result)};
  completion.Resolve();
}

void BackgroundDownloaderWindows::getExistingDownloadTasks(React::ReactPromise<React::JSValue> &&result) noexcept
{
  auto downloader = m_downloader;
  Completion<React::JSValue> completion{downloader->context, std::move(result)};
  Post(downloader, [downloader, completion](IBackgroundCopyManager *manager) {
    // The app asks for the task list at startup, and by then the JS listeners are in place, so
    // events from re-adopted transfers arrive.
    bool restore = false;
    {
      std::lock_guard lock{downloader->mutex};
      restore = !downloader->restored && manager != nullptr;
      downloader->restored = downloader->restored || manager != nullptr;
    }
    if (restore) {
      Restore(downloader, manager);
    }

    React::JSValueArray tasks;
    {
      std::lock_guard lock{downloader->mutex};
      for (auto const &[id, task] : downloader->tasks) {
        tasks.push_back(React::JSValueObject{
            {"id", task->id},
            {"metadata", task->metadata},
            {"state", static_cast<double>(task->state)},
            {"bytesDownloaded", static_cast<double>(task->bytesDownloaded)},
            {"bytesTotal", static_cast<double>(task->bytesTotal)},
            {"errorCode", static_cast<double>(task->errorCode)},
            {"destination", task->destinationAsGiven},
        });
      }
    }
    completion.Resolve(React::JSValue{std::move(tasks)});
  });
}

void BackgroundDownloaderWindows::setLogsEnabled(bool enabled) noexcept
{
  std::lock_guard lock{m_downloader->mutex};
  m_downloader->logsEnabled = enabled;
}

void BackgroundDownloaderWindows::setMaxParallelDownloads(double /*max*/) noexcept
{
  // BITS schedules the queue itself.
}

void BackgroundDownloaderWindows::setAllowsCellularAccess(bool /*allows*/) noexcept
{
  // Per-download on Windows: isAllowedOverMetered picks the job's cost policy.
}

void BackgroundDownloaderWindows::setNotificationGroupingConfig(React::JSValueObject /*config*/) noexcept
{
  // Download notifications are an Android foreground-service feature; Windows shows none.
}

void BackgroundDownloaderWindows::addListener(std::string /*eventName*/) noexcept {}

void BackgroundDownloaderWindows::removeListeners(double /*count*/) noexcept {}

} // namespace winrt::BackgroundDownloaderWindows
