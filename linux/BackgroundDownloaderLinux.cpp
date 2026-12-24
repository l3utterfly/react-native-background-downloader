#include "BackgroundDownloaderLinux.h"
#include <api/Http.h>
#include <api/NativeModule.h>
#include <api/Paths.h>
#include <folly/json.h>
#include <glib.h>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>

namespace layla {
namespace {
namespace fs = std::filesystem;
using Json = folly::dynamic;
using Clock = std::chrono::steady_clock;

// A connection that breaks off is tried again from where it stopped. With no byte in this many tries
// in a row (some ten minutes offline) the download fails, and starting it again picks up the partial.
constexpr auto RetryDelay = std::chrono::seconds(5);
constexpr int MaxTriesWithoutProgress = 120;
constexpr long StallSeconds = 60;
constexpr auto KeepFailedFor = std::chrono::hours(24 * 3);

struct File {
  int fd = -1;
  File() = default;
  File(const File&) = delete;
  ~File() { reset(); }
  void reset() { if (fd >= 0) ::close(fd); fd = -1; }
};

void systemError(const char* action) { throw std::system_error(errno, std::generic_category(), action); }

void privateDirectory(const fs::path& dir) {
  if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) systemError("Create download directory");
  if (!fs::is_directory(fs::symlink_status(dir))) throw std::runtime_error("Invalid download directory");
}

std::string digest(const std::string& id) {
  auto* hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, id.data(), id.size());
  std::string result(hash);
  g_free(hash);
  return result;
}

std::string header(const http::Headers& headers, const char* key) {
  for (const auto& [name, value] : headers)
    if (!g_ascii_strcasecmp(name.c_str(), key)) return value;
  return {};
}

std::optional<int64_t> number(std::string_view s) {
  int64_t result;
  auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), result);
  if (error != std::errc() || end != s.data() + s.size() || result < 0) return {};
  return result;
}

// A resumed GET requests every remaining byte of the same representation.
int64_t rangeTotal(std::string_view range, int64_t offset) {
  if (range.starts_with("bytes ")) {
    range.remove_prefix(6);
    auto dash = range.find('-'), slash = range.find('/');
    if (dash < slash && slash != range.npos) {
      auto first = number(range.substr(0, dash));
      auto last = number(range.substr(dash + 1, slash - dash - 1));
      auto total = number(range.substr(slash + 1));
      if (first == offset && last && total && *total > offset && *last == *total - 1) return *total;
    }
  }
  throw std::runtime_error("Invalid HTTP Content-Range for the partial download");
}

struct Transfer {
  std::shared_ptr<http::Handle> request;
  File file;
  int64_t offset = 0, bytes = 0, total = -1, lastBytes = 0;
  Clock::time_point lastUpdate = Clock::now();
  std::string error;
};

struct Job {
  Job(Json saved, const fs::path& store)
      : record(std::move(saved)), id(options().at("id").getString()),
        destination(toNativePath(options().at("destination").getString())),
        journal(store / (digest(id) + ".json")),
        partial(destination.parent_path() / ".layla-downloads" / (digest(id) + ".part")) {
    const auto& url = options().at("url").getString();
    if (id.empty() || url.find('\0') != url.npos || !destination.is_absolute() ||
        destination.native().find('\0') != std::string::npos || !destination.has_filename() ||
        !(url.starts_with("https://") || url.starts_with("http://")))
      throw std::runtime_error("A download needs an id, HTTP URL and absolute destination file");
  }

  const Json& options() const { return record.at("options"); }
  const std::string& phase() const { return record.at("phase").getString(); }
  void save() const {
    const auto data = folly::toJson(record);
    GError* error = nullptr;
    const auto flags = static_cast<GFileSetContentsFlags>(G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE);
    if (!g_file_set_contents_full(journal.c_str(), data.data(), data.size(), flags, 0600, &error)) {
      std::string message = error->message;
      g_error_free(error);
      throw std::runtime_error(message);
    }
  }
  void interrupt() {
    if (!transfer) return;
    if (transfer->request) transfer->request->cancel();
    transfer->file.reset();
    transfer.reset();
  }
  Json completion() const {
    const auto& bytes = record.at("size");
    return Json::object("location", options().at("destination"))("bytesDownloaded", bytes)("bytesTotal", bytes);
  }
  Json record;
  std::string id;
  fs::path destination, journal, partial;
  std::shared_ptr<Transfer> transfer;
  int triesWithoutProgress = 0;
};

// All mutations, including HTTP callbacks, hold this mutex. Closing a request invalidates its
// callbacks and closes its writer before a resume, replacement or removal touches the partial.
class Downloads : public std::enable_shared_from_this<Downloads> {
 public:
  explicit Downloads(std::shared_ptr<facebook::react::CallInvoker> invoker) : invoker_(std::move(invoker)) {}

  void close() {
    std::lock_guard lock(mutex_);
    closed_ = true;
    for (auto& [id, job] : jobs_) job->interrupt();
    ownership_.reset();
    closing_.notify_all();
  }

  void download(const Json& options) {
    std::lock_guard lock(mutex_);
    std::string id;
    try {
      id = options.at("id").getString();
      load();
      auto job = std::make_shared<Job>(Json::object("options", options)("phase", "active")("validator", ""), store_);
      std::string abandoned;
      for (auto& [otherId, other] : jobs_) {
        if (otherId == id || other->destination != job->destination) continue;
        if (other->phase() != "failed") throw std::runtime_error("Another download owns this destination");
        abandoned = otherId;
      }
      if (!abandoned.empty()) erase(abandoned);
      // The same file again after a failure: If-Range makes the server check that it has not changed.
      if (auto last = jobs_.find(id); last != jobs_.end() && last->second->phase() == "failed" &&
          last->second->destination == job->destination &&
          last->second->options().at("url") == job->options().at("url")) {
        job->record["validator"] = last->second->record.at("validator");
        jobs_.erase(last);
      } else {
        erase(id);
        fs::remove(job->partial);
      }
      fs::create_directories(job->destination.parent_path());
      privateDirectory(job->partial.parent_path());
      job->save();
      jobs_.emplace(id, job);
      launch(job);
    } catch (const std::exception& e) {
      emit("downloadFailed", Json::object("id", id)("error", e.what())("errorCode", -1));
    }
  }

  Json existing() {
    std::lock_guard lock(mutex_);
    load();
    Json result = Json::array;
    for (const auto& [id, job] : jobs_) {
      if (job->phase() == "failed") continue;
      auto bytes = job->transfer ? job->transfer->bytes : fileSize(job->partial);
      auto total = job->transfer ? job->transfer->total : job->record.getDefault("size", 0).asInt();
      Json info = Json::object("id", id)("destination", job->options().at("destination"))
          ("metadata", job->options().getDefault("metadata", ""))("state", job->phase() == "paused" ? 1 : 0)
          ("bytesDownloaded", bytes)("bytesTotal", std::max<int64_t>(total, 0))("errorCode", 0);
      if (job->phase() == "complete") {
        info["completion"] = job->completion();
        info["bytesDownloaded"] = total;
      }
      result.push_back(std::move(info));
    }
    return result;
  }

  void activate() {
    std::lock_guard lock(mutex_);
    load();
    // launch can retire a failed job. Keep the iterator on the next one.
    for (auto it = jobs_.begin(); it != jobs_.end();) {
      auto job = (it++)->second;
      if (job->phase() == "active" && !job->transfer) launch(job);
      if (job->phase() == "ready") {
        try { complete(*job); }
        catch (const std::exception& e) { failed(job, e.what(), -1); }
      }
    }
  }

  bool updateHeaders(const std::string& id, const Json& headers) {
    std::lock_guard lock(mutex_);
    load();
    auto it = jobs_.find(id);
    if (it == jobs_.end() || it->second->phase() != "paused" || !headers.isObject()) return false;
    auto& job = *it->second;
    job.record["options"]["headers"] = headers;
    job.save();
    return true;
  }

  void control(const std::string& id, const std::string& method) {
    std::lock_guard lock(mutex_);
    load();
    auto it = jobs_.find(id);
    if (it == jobs_.end()) return;
    auto job = it->second;
    // The app stops what is left of a failed download before it tries again. Its partial stays for that.
    if (job->phase() == "failed") return;
    if (method == "stopTask" || (method == "completeHandler" && job->phase() == "complete")) {
      erase(id);
    } else if (method == "pauseTask" && job->phase() == "active") {
      job->interrupt();
      job->record["phase"] = "paused";
      job->save();
    } else if (method == "resumeTask" && job->phase() == "paused") {
      job->record["phase"] = "active";
      job->save();
      launch(job);
    }
  }

 private:
  void load() {
    if (closed_) throw std::runtime_error("Download module has closed");
    if (ownership_.fd >= 0) return;
    store_ = fs::path(appDirectories().localState) / "background-downloads";
    privateDirectory(store_);
    File owner;
    owner.fd = ::open((store_ / "lock").c_str(), O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600);
    if (owner.fd < 0 || flock(owner.fd, LOCK_EX | LOCK_NB)) systemError("Lock download profile");
    decltype(jobs_) restored;
    for (const auto& file : fs::directory_iterator(store_)) {
      if (file.path().extension() != ".json") continue;
      std::ifstream stream(file.path());
      auto job = std::make_shared<Job>(folly::parseJson(std::string(std::istreambuf_iterator<char>(stream), {})), store_);
      if (file.path() != job->journal) throw std::runtime_error("Unexpected download journal name");
      restored.emplace(job->id, job);
    }
    jobs_.swap(restored);
    ownership_.fd = owner.fd;
    owner.fd = -1;
    // What nobody came back for would fill the disk unseen.
    for (auto it = jobs_.begin(); it != jobs_.end();) {
      auto job = (it++)->second;
      if (job->phase() == "failed" && fs::file_time_type::clock::now() - fs::last_write_time(job->journal) > KeepFailedFor)
        erase(job->id);
    }
  }

  static int64_t fileSize(const fs::path& path) {
    return fs::exists(path) ? static_cast<int64_t>(fs::file_size(path)) : 0;
  }

  void erase(const std::string& id) {
    auto it = jobs_.find(id);
    if (it == jobs_.end()) return;
    it->second->interrupt();
    fs::remove(it->second->journal);
    fs::remove(it->second->partial);
    jobs_.erase(it);
  }

  void emit(const char* event, Json value) {
    if (!closed_) emitToDeviceEmitter(invoker_, event, std::move(value));
  }
  void failed(const std::shared_ptr<Job>& job, const std::string& reason, int64_t code, bool keep = false) {
    try {
      if (keep) {
        job->record["phase"] = "failed";
        job->save();
      } else {
        erase(job->id);
      }
    } catch (const std::exception& e) {
      jobs_.erase(job->id);
      emit("downloadFailed", Json::object("id", job->id)("error", reason + ": " + e.what())("errorCode", code));
      return;
    }
    emit("downloadFailed", Json::object("id", job->id)("error", reason)("errorCode", code));
  }
  // "ready" is durable proof that every byte was received, before the atomic rename. A
  // process can exit on either side of rename and still deliver the exact completion receipt.
  void complete(Job& job) {
    auto size = job.record.at("size").asInt();
    if (fs::exists(job.partial)) {
      if (fileSize(job.partial) != size) throw std::runtime_error("Completed download changed before publication");
      fs::rename(job.partial, job.destination);
    }
    if (!fs::is_regular_file(job.destination) || fileSize(job.destination) != size)
      throw std::runtime_error("Completed download is missing");
    job.record["phase"] = "complete";
    job.save();
    auto payload = job.completion();
    payload["id"] = job.id;
    emit("downloadComplete", std::move(payload));
  }

  void launch(const std::shared_ptr<Job>& job);
  void finish(const std::shared_ptr<Job>& job, const std::shared_ptr<Transfer>& transfer,
              const std::string& error, long status);
  bool retry(const std::shared_ptr<Job>& job, const Transfer& transfer);
  void response(Job& job, Transfer& transfer, const http::Response& response);
  void write(Job& job, Transfer& transfer, const char* data, size_t size);

  std::mutex mutex_;
  std::condition_variable closing_;
  File ownership_;
  fs::path store_;
  std::map<std::string, std::shared_ptr<Job>> jobs_;
  std::shared_ptr<facebook::react::CallInvoker> invoker_;
  bool closed_ = false;
};

void Downloads::launch(const std::shared_ptr<Job>& job) {
  auto transfer = std::make_shared<Transfer>();
  try {
    http::Request request;
    request.url = job->options().at("url").getString();
    request.httpOnly = true;
    request.stallSeconds = StallSeconds;
    if (auto* headers = job->options().get_ptr("headers"); headers && headers->isObject()) {
      for (const auto& [name, value] : headers->items()) {
        auto key = name.getString(), text = value.getString();
        if (key.empty() || key.find_first_of(":\r\n\0", 0, 4) != key.npos ||
            text.find_first_of("\r\n\0", 0, 3) != text.npos)
          throw std::runtime_error("Invalid download header");
        if (g_ascii_strcasecmp(key.c_str(), "Range") && g_ascii_strcasecmp(key.c_str(), "If-Range") &&
            g_ascii_strcasecmp(key.c_str(), "Accept-Encoding")) request.headers.emplace_back(key, text);
      }
    }
    // Use a Range header directly. CURLOPT_RESUME_FROM_LARGE rejects a full 200 response
    // before we can truncate and start over when the server ignores Range or the entity changed.
    request.headers.emplace_back("Accept-Encoding", "identity");
    const auto& validator = job->record.at("validator").getString();
    if (!validator.empty()) transfer->offset = fileSize(job->partial);
    transfer->bytes = transfer->offset;
    if (transfer->offset) {
      request.headers.emplace_back("Range", "bytes=" + std::to_string(transfer->offset) + "-");
      request.headers.emplace_back("If-Range", validator);
    }
    job->transfer = transfer;
    auto self = shared_from_this();
    http::Callbacks callbacks;
    callbacks.onResponse = [self, job, transfer](const http::Response& result) {
      std::lock_guard lock(self->mutex_);
      if (job->transfer != transfer) return;
      try { self->response(*job, *transfer, result); }
      catch (const std::exception& e) { transfer->error = e.what(); transfer->request->cancel(); }
    };
    callbacks.onData = [self, job, transfer](const char* data, size_t size) {
      std::lock_guard lock(self->mutex_);
      if (job->transfer != transfer || transfer->file.fd < 0 || !transfer->error.empty()) return;
      try { self->write(*job, *transfer, data, size); }
      catch (const std::exception& e) { transfer->error = e.what(); transfer->request->cancel(); }
    };
    callbacks.onComplete = [self, job, transfer](const std::string& error, bool, long status) {
      std::lock_guard lock(self->mutex_);
      if (job->transfer == transfer) self->finish(job, transfer, error, status);
    };
    transfer->request = http::start(std::move(request), std::move(callbacks));
  } catch (const std::exception& e) {
    failed(job, e.what(), -1);
  }
}

void Downloads::response(Job& job, Transfer& transfer, const http::Response& res) {
  if (res.status != 200 && res.status != 206) return;
  const auto encoding = header(res.headers, "Content-Encoding");
  if (!encoding.empty() && g_ascii_strcasecmp(encoding.c_str(), "identity"))
    throw std::runtime_error("Download server returned an encoded representation");
  auto etag = header(res.headers, "ETag");
  const auto validator = !etag.empty() && !etag.starts_with("W/") ? etag : header(res.headers, "Last-Modified");
  const bool ranged = res.status == 206;
  if (ranged) {
    if (!transfer.offset || (!validator.empty() && validator != job.record.at("validator").getString()))
      throw std::runtime_error("Partial response does not match the download");
    transfer.total = rangeTotal(header(res.headers, "Content-Range"), transfer.offset);
    if (res.contentLength >= 0 && res.contentLength != transfer.total - transfer.offset)
      throw std::runtime_error("Range length mismatch");
  } else {
    transfer.bytes = transfer.offset = 0;
    transfer.total = res.contentLength;
  }
  transfer.file.fd = ::open(job.partial.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC |
      (ranged ? O_APPEND : O_CREAT | O_TRUNC), 0600);
  if (transfer.file.fd < 0) systemError("Open partial download");
  struct stat info{};
  if (fstat(transfer.file.fd, &info) || !S_ISREG(info.st_mode) || info.st_size != transfer.offset)
    throw std::runtime_error("Partial download changed");
  if (!ranged) job.record["validator"] = validator;
  job.record["size"] = transfer.total;
  job.save();
  transfer.lastBytes = transfer.bytes;
  Json headers = Json::object();
  for (const auto& [name, value] : res.headers) headers[name] = value;
  emit("downloadBegin", Json::object("id", job.id)("expectedBytes", std::max<int64_t>(0, transfer.total))
       ("headers", std::move(headers)));
}

void Downloads::write(Job& job, Transfer& transfer, const char* data, size_t size) {
  while (size) {
    auto n = ::write(transfer.file.fd, data, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) systemError("Write partial download");
    data += n;
    size -= n;
    transfer.bytes += n;
  }
  const auto now = Clock::now();
  auto elapsed = std::chrono::duration<double, std::milli>(now - transfer.lastUpdate).count();
  if (elapsed >= std::max(250., job.options().getDefault("progressInterval", 1000).asDouble()) ||
      transfer.bytes - transfer.lastBytes >= job.options().getDefault("progressMinBytes", 1048576).asDouble()) {
    transfer.lastBytes = transfer.bytes;
    transfer.lastUpdate = now;
    emit("downloadProgress", Json::array(Json::object("id", job.id)("bytesDownloaded", transfer.bytes)
        ("bytesTotal", std::max<int64_t>(0, transfer.total))));
  }
}

// Launches the job again shortly, unless it has made no progress for too long. Holds the mutex.
bool Downloads::retry(const std::shared_ptr<Job>& job, const Transfer& transfer) {
  job->triesWithoutProgress = transfer.bytes > transfer.offset ? 1 : job->triesWithoutProgress + 1;
  if (closed_ || job->triesWithoutProgress >= MaxTriesWithoutProgress) return false;
  std::thread([self = shared_from_this(), job] {
    std::unique_lock lock(self->mutex_);
    if (self->closing_.wait_for(lock, RetryDelay, [&] { return self->closed_; })) return;
    // It may have been paused, resumed, replaced or removed meanwhile.
    auto current = self->jobs_.find(job->id);
    if (current != self->jobs_.end() && current->second == job && job->phase() == "active" && !job->transfer)
      self->launch(job);
  }).detach();
  return true;
}

void Downloads::finish(const std::shared_ptr<Job>& job, const std::shared_ptr<Transfer>& transfer,
                       const std::string& error, long status) {
  job->transfer.reset();
  bool interrupted = false;
  try {
    if (status == 416 && transfer->offset) {
      transfer->file.reset();
      job->record["validator"] = "";
      job->save();
      launch(job);
      return;
    }
    if (!transfer->error.empty()) throw std::runtime_error(transfer->error);
    interrupted = error.empty() ? status == 408 || status == 429 || status >= 500 : transfer->request->interrupted();
    if (interrupted && retry(job, *transfer)) {
      transfer->file.reset();
      return;
    }
    if (!error.empty()) throw std::runtime_error(error);
    if (status != 200 && status != 206) throw std::runtime_error("HTTP " + std::to_string(status));
    if (transfer->file.fd < 0 || (transfer->total >= 0 && transfer->bytes != transfer->total))
      throw std::runtime_error("Incomplete download");
    if (::fdatasync(transfer->file.fd)) systemError("Flush partial download");
    transfer->file.reset();
    job->record["phase"] = "ready";
    job->record["size"] = transfer->bytes;
    job->save();
    complete(*job);
  } catch (const std::exception& e) {
    transfer->file.reset();
    failed(job, e.what(), status >= 400 ? 0x80190000L + status : -1, interrupted);
  }
}

class BackgroundDownloader final : public NativeModule {
 public:
  explicit BackgroundDownloader(const std::shared_ptr<facebook::react::CallInvoker>& invoker)
      : NativeModule("RNBackgroundDownloader", invoker), downloads_(std::make_shared<Downloads>(invoker)) {
    asyncMethod("download", [downloads = downloads_](const Json& args) {
      downloads->download(args.at(0));
      return nullptr;
    });
    asyncMethod("getExistingDownloadTasks", [downloads = downloads_](const Json&) { return downloads->existing(); });
    asyncMethod("resumeInterruptedDownloads", [downloads = downloads_](const Json&) {
      downloads->activate();
      return nullptr;
    });
    for (std::string name : {"pauseTask", "resumeTask", "stopTask", "completeHandler"}) {
      asyncMethod(name, [downloads = downloads_, name](const Json& args) {
        downloads->control(args.at(0).getString(), name);
        return nullptr;
      });
    }
    asyncMethod("updateTaskHeaders", [downloads = downloads_](const Json& args) {
      return downloads->updateHeaders(args.at(0).getString(), args.at(1));
    });
    for (auto name : {"addListener", "removeListeners", "setLogsEnabled", "setMaxParallelDownloads",
                      "setAllowsCellularAccess", "setNotificationGroupingConfig"})
      syncMethod(name, [](const Json&) { return nullptr; });
  }
  ~BackgroundDownloader() override { downloads_->close(); }
 private:
  std::shared_ptr<Downloads> downloads_;
};
}

std::shared_ptr<facebook::react::TurboModule> makeBackgroundDownloaderModule(
    const std::shared_ptr<facebook::react::CallInvoker>& invoker) {
  return std::make_shared<BackgroundDownloader>(invoker);
}
}
