// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// Package installs on the PS4: the console's background transfer service (libSceBgft), handed a package on a drive
// the way the PS4's homebrew installers do it (flatz's remote installer, Itemzflow, ezRemote). The console copies
// the package in itself, lists it under Notifications > Downloads and finishes it should the app close; the app
// follows its progress. One install at a time, as on the PS5.
#include "goldhen.hpp"
#include "packages.hpp"
#include "ps4_log.hpp"
#include "worker_thread.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <unistd.h>

extern "C" {
int sceSysmoduleLoadModuleInternal(std::uint32_t id);
int sceBgftServiceIntInit(void* params);
int sceBgftServiceIntDownloadRegisterTaskByStorageEx(void* params, int* task);
int sceBgftServiceDownloadStartTask(int task);
int sceBgftServiceDownloadGetProgress(int task, void* progress);
}

namespace packages {
namespace {
constexpr std::uint32_t kBgftModule = 0x8000002A;
constexpr std::size_t kServiceHeap = 1024 * 1024;
// What Itemzflow sends a package in the background with: the console lists the task in its Downloads.
constexpr std::int32_t kDisableCdnQueryParam = 0x10000;
constexpr std::uint32_t kInstalled = 0x80990088, kInstalledToo = 0x80990015, kInstalling = 0x80990086;

// The structures as the console reads and fills them. The toolchain's Bgft.h gives the progress (and the package
// size) 32-bit fields, the console's are 64-bit (Itemzflow's layout); the spare room guards against a firmware that
// writes more.
struct DownloadParam {
  std::int32_t user_id, entitlement_type;
  const char *id, *content_url, *content_ex_url, *content_name, *icon_path, *sku_id;
  std::int32_t option;
  const char *playgo_scenario_id, *release_date, *package_type, *package_sub_type;
  std::uint64_t package_size;
};
struct DownloadParamEx { DownloadParam param; std::uint32_t slot; };
struct Progress {
  std::uint32_t bits;
  std::int32_t error;
  std::uint64_t length, transferred, length_total, transferred_total;
  std::uint32_t index, count, rest_seconds, rest_seconds_total;
  std::int32_t preparing_percent, local_copy_percent;
  std::uint8_t spare[64];
};
struct ServiceParams { void* heap; std::size_t heap_size; };

struct Job {
  std::string path, name;
  Snapshot snapshot;
  std::atomic<bool> cancelled{false};
  std::mutex mutex;
  WorkerThread worker;
};
std::mutex guard;
std::shared_ptr<Job> active;
std::uint32_t next_id = 1;

bool terminal(const std::string& state) { return state == "completed" || state == "failed" || state == "cancelled"; }

// The reason and the console's code, as the PS5's installer words a refusal.
std::string refusal(const char* reason, int code) {
  char hex[16];
  std::snprintf(hex, sizeof hex, "%08x", static_cast<unsigned>(code));
  return std::string(reason) + " (0x" + hex + ")";
}

void finish(Job& job, const char* state, const std::string& error = {}) {
  std::lock_guard lock(job.mutex);
  job.snapshot.state = job.cancelled ? "cancelled" : state;
  job.snapshot.error = error;
}

// The console's installer serves only privileged callers: a plain app's sceBgftServiceIntInit is refused
// (0x80990050 on 11.00). Its calls are made lifted (goldhen.hpp), as Itemzflow's and ezRemote's are.
using goldhen::Lifted;

// The service starts once, for the app's life; its answer stands for every install after it.
//
// It is only the background transfer service (libSceBgft), not the app-install utility (libSceAppInstUtil). That
// one is privileged: a plain app's call to load it is refused (0x80020008 on 11.00), and 0.1.0 Beta 1 called into
// it after the refusal and the whole app died (the install utility's functions were never bound). The content ID
// is read from the package here instead (content_id_of), so the install utility is not needed, and a module that
// does not load (!= 0) is never called. The service itself refuses a plain app (0x80990050): it starts lifted.
int start_service() {
  static std::mutex mutex;
  static bool started = false;
  static int result = 0;
  std::lock_guard lock(mutex);
  if (started) return result;
  started = true;
  Lifted lifted;
  const int loaded = sceSysmoduleLoadModuleInternal(kBgftModule);
  ps4_log::write("[PS4-REACT] packages: load libSceBgft 0x%08x", static_cast<unsigned>(loaded));
  // A module that did not load has no bound functions: calling one would fault, so the install fails here instead.
  if (loaded != 0) {
    result = loaded;
    return result;
  }
  static ServiceParams params{std::calloc(1, kServiceHeap), kServiceHeap};
  result = params.heap ? sceBgftServiceIntInit(&params) : -1;
  ps4_log::write("[PS4-REACT] packages: transfer service 0x%08x", static_cast<unsigned>(result));
  return result;
}

// A PS4 package starts with \x7FCNT and names its content ID at 0x40; a PS5 one starts with \x7FFIH.
std::string content_id_of(const std::string& path, std::string& error) {
  char header[0x40 + 36] = {};
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) { error = "The package could not be opened."; return {}; }
  const ssize_t got = ::read(fd, header, sizeof header);
  ::close(fd);
  const bool whole = got == static_cast<ssize_t>(sizeof header);
  if (whole && !std::memcmp(header, "\x7F" "FIH", 4)) error = "This is a PS5 package. A PS4 can't install it.";
  else if (!whole || std::memcmp(header, "\x7F" "CNT", 4)) error = "The file is not a PS4 package.";
  return error.empty() ? std::string(header + 0x40, strnlen(header + 0x40, 36)) : std::string();
}

void run(std::shared_ptr<Job> job) {
  std::string error;
  const std::string content_id = content_id_of(job->path, error);
  if (content_id.empty()) { finish(*job, "failed", error.empty() ? "The package names no content ID." : error); return; }
  if (const int result = start_service()) { finish(*job, "failed", refusal("The console's installer did not start.", result)); return; }

  // The service reads the internal drive through its /user view of /data.
  const std::string url = job->path.starts_with("/data/") ? "/user" + job->path : job->path;
  DownloadParamEx params{};
  params.param.entitlement_type = 5;
  params.param.id = "";
  params.param.content_url = url.c_str();
  params.param.content_name = job->name.empty() ? content_id.c_str() : job->name.c_str();
  params.param.icon_path = "";
  params.param.playgo_scenario_id = "0";
  params.param.option = kDisableCdnQueryParam;
  int task = -1;
  int result, start = 0;
  {
    Lifted lifted;
    result = sceBgftServiceIntDownloadRegisterTaskByStorageEx(&params, &task);
    if (!result) start = sceBgftServiceDownloadStartTask(task);
  }
  ps4_log::write("[PS4-REACT] packages: %s registered 0x%08x, task %d", content_id.c_str(), static_cast<unsigned>(result), task);
  const auto code = static_cast<std::uint32_t>(result);
  // Already on the console (an install the app did not see finish, as when it closed mid-way): it is done.
  if (code == kInstalled || code == kInstalledToo) {
    std::lock_guard lock(job->mutex);
    job->snapshot.content_id = content_id;
    job->snapshot.state = job->cancelled ? "cancelled" : "completed";
    job->snapshot.status = "playable";
    return;
  }
  // Also an install of it that failed before: the console keeps it in its list (Beta 1 testers' tries again all ended
  // here), so the player is told where to clear it.
  if (code == kInstalling) {
    finish(*job, "failed", refusal("The PS4 already has this in Notifications, Downloads. If it stopped there, delete it, then try again.", result));
    return;
  }
  if (result) { finish(*job, "failed", refusal("The console refused the package.", result)); return; }
  if (start) { finish(*job, "failed", refusal("The console did not start the install.", start)); return; }
  {
    std::lock_guard lock(job->mutex);
    job->snapshot.content_id = content_id;
    job->snapshot.state = "installing";
    job->snapshot.status = "transferring";
  }

  // Twice a second until the copy is in. An error the console reports before a byte moved is waited out for ten
  // seconds (ezRemote waits for the first byte before it believes one); a status that stays unreadable once the
  // bytes are all in means the task finished and left the console's list.
  bool shown = false;
  int unreadable = 0, erring = 0;
  while (!job->cancelled) {
    usleep(500 * 1000);
    Progress progress{};
    // Read plainly first; a refusal is asked again lifted (the service may serve only the privileged here too).
    if ((result = sceBgftServiceDownloadGetProgress(task, &progress))) {
      Lifted lifted;
      result = sceBgftServiceDownloadGetProgress(task, &progress);
    }
    if (result) {
      if (++unreadable < 20) continue;
      std::lock_guard lock(job->mutex);
      Snapshot& s = job->snapshot;
      const bool done = s.total && s.written >= s.total;
      s.state = done ? "completed" : "failed";
      if (done) s.status = "playable";
      else s.error = refusal("The install's progress could not be read.", result);
      ps4_log::write("[PS4-REACT] packages: %s progress unreadable 0x%08x; %s", content_id.c_str(), static_cast<unsigned>(result), s.state.c_str());
      return;
    }
    unreadable = 0;
    // The first reading in full, to check the layout above on new firmware.
    if (!shown && progress.length) {
      shown = true;
      ps4_log::write("[PS4-REACT] packages: %s progress %llu of %llu, error 0x%08x, bits 0x%x", content_id.c_str(),
                     static_cast<unsigned long long>(progress.transferred), static_cast<unsigned long long>(progress.length),
                     static_cast<unsigned>(progress.error), progress.bits);
    }
    if (progress.error && (progress.transferred || ++erring >= 20)) {
      ps4_log::write("[PS4-REACT] packages: %s failed 0x%08x", content_id.c_str(), static_cast<unsigned>(progress.error));
      finish(*job, "failed", refusal("The console stopped the install.", progress.error));
      return;
    }
    if (!progress.error) erring = 0;
    std::lock_guard lock(job->mutex);
    Snapshot& s = job->snapshot;
    if (!progress.length) continue;
    s.written = progress.transferred;
    s.total = progress.length;
    if (progress.transferred < progress.length) continue;
    s.state = "completed";
    s.status = "playable";
    ps4_log::write("[PS4-REACT] packages: %s installed", content_id.c_str());
    return;
  }
  finish(*job, "cancelled");
}
}

std::uint32_t install(std::string path, std::string name, std::string& error) {
  std::lock_guard lock(guard);
  if (active) { error = "A package is already installing; poll its completion first."; return 0; }
  auto job = std::make_shared<Job>();
  job->path = std::move(path);
  job->name = std::move(name);
  job->snapshot.id = next_id++;
  active = job;
  if (!job->worker.start([job] { run(job); }, 256 * 1024)) {
    active.reset();
    error = "Cannot start the installer thread.";
    return 0;
  }
  return job->snapshot.id;
}

// Stops following it; the console finishes what it accepted.
void cancel(std::uint32_t id) {
  std::lock_guard lock(guard);
  if (active && active->snapshot.id == id) active->cancelled = true;
}

std::vector<Snapshot> poll() {
  std::lock_guard lock(guard);
  if (!active) return {};
  Snapshot snapshot;
  { std::lock_guard job_lock(active->mutex); snapshot = active->snapshot; }
  if (terminal(snapshot.state)) { active->worker.join(); active.reset(); }
  return {snapshot};
}

void stop() {
  std::shared_ptr<Job> job;
  { std::lock_guard lock(guard); job = active; }
  if (!job) return;
  cancel(job->snapshot.id);
  job->worker.join();
  std::lock_guard lock(guard);
  active.reset();
}
}
