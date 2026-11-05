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
#include "service_host.hpp"
#include "worker_thread.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <orbis/UserService.h>
#include <sys/stat.h>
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

// PS4 Beta 3: what a file that is not a package is, from its first bytes, and those bytes in the log. A download
// carried from Beta 1 into 2.1 finished and read only "not a PS4 package", with Install offered again and again.
std::string not_a_package(const std::string& path, const char* header, ssize_t got) {
  char hex[16 * 3 + 1] = {};
  for (ssize_t i = 0; i < std::min<ssize_t>(got, 16); i++) std::snprintf(hex + i * 3, 4, "%02x ", static_cast<unsigned char>(header[i]));
  ps4_log::write("[PS4-REACT] packages: not a package (%zd bytes read): %s%s", got, hex, path.c_str());
  if (got <= 0) return "The downloaded file is empty. Download it again.";
  if (std::all_of(header, header + got, [](char c) { return c == 0; })) return "The download is damaged: its start was never written. Download it again.";
  const std::string_view head(header, got);
  if (head.starts_with("Rar!") || head.starts_with("PK\x03\x04") || head.starts_with("7z\xBC\xAF\x27\x1C"))
    return "The file is an archive, not a PS4 package. Pick another source.";
  if (const auto first = head.find_first_not_of(" \t\r\n"); first != std::string_view::npos && head[first] == '<')
    return "The host sent a web page instead of the file. Pick another source.";
  return "The file is not a PS4 package.";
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
  else if (!whole || std::memcmp(header, "\x7F" "CNT", 4)) error = not_a_package(path, header, got);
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
  // PS4 Beta 4: Jobee'sLair's own package. The console says it has the app, newer package or not, and nothing goes
  // in (Beta 3 called that installed): the app is updated by the background service once it closes (update_self).
  if ((code == kInstalled || code == kInstalledToo) && content_id.starts_with("IV0000-JOBE00001_")) {
    finish(*job, "failed", "This is Jobee'sLair itself: it can't install over itself while it is open. Use its update instead.");
    return;
  }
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
      bool done = false, held = false;
      { std::lock_guard lock(job->mutex); done = job->snapshot.total && job->snapshot.written >= job->snapshot.total; }
      // PS4 Beta 3: the task can leave the console's list before its bytes are all in (0x80990019 a minute into
      // Horizon's 76 GB, Fortnite, Spider-Man), while the console goes on installing it (Notifications, Downloads).
      // The title's folders on the console say so: the install is handed over ("console"), not failed.
      if (!done && content_id.size() >= 16 && content_id[6] == '-') {
        bool known = false;
        const std::vector<bool> found = installed({content_id.substr(7, 9)}, known);
        held = known && found.front();
      }
      std::lock_guard lock(job->mutex);
      Snapshot& s = job->snapshot;
      s.state = done || held ? "completed" : "failed";
      if (done) s.status = "playable";
      else if (held) s.status = "console";
      else s.error = refusal("The install's progress could not be read.", result);
      ps4_log::write("[PS4-REACT] packages: %s progress unreadable 0x%08x; %s%s", content_id.c_str(), static_cast<unsigned>(result),
                     s.state.c_str(), held ? ", the console holds the title" : "");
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

// 0.1.3 (PS4 Beta 3): a game deleted from the console's home screen leaves none of its folders: the game's, its
// update's and its listing's (appmeta), on the console's drive or the extended one. Any one of them still there
// counts as installed, so a game is only taken as deleted when the console holds nothing of it. The app's sandbox
// sees none of these: they are looked at lifted, briefly (a download opening a file in that instant could fail, the
// same small risk the lifted progress reads take).
// `games_only`: the game itself, its own folder (an update alone leaves /user/patch and appmeta, which a GTA V update
// installed before the game did: the console listed it as "Cannot install").
std::vector<bool> installed(const std::vector<std::string>& titles, bool& known, bool games_only) {
  static constexpr const char* kPlaces[] = {"/user/app/", "/mnt/ext0/user/app/", "/user/patch/", "/user/appmeta/",
                                            "/mnt/ext0/user/patch/", "/user/appmeta/external/"};
  const std::size_t places = games_only ? 2 : std::size(kPlaces);
  std::vector<bool> out(titles.size(), false);
  Lifted lifted;
  known = lifted.lifted();
  if (!known) return out;
  for (std::size_t i = 0; i < titles.size(); ++i)
    for (const char* place : std::span(kPlaces, places)) {
      struct stat info;
      if (stat((place + titles[i]).c_str(), &info) == 0) {
        out[i] = true;
        break;
      }
    }
  return out;
}

// PS4 Beta 4: a package at a web address, handed to the console's own downloader as flatz's remote installer does it
// (content ID, package type and size from the package's header, read by the app; the foreground user). The console
// downloads and installs it by itself, listed in Notifications > Downloads, and goes on with the app closed or a game
// running. Registered and started here, then left: `progress` reads the task by its number, from this run or a later one.
// The task's number, -2 when the console already has the title, -1 on a refusal (`error` says which).
int fetch(const std::string& url, const std::string& name, const std::string& content_id, const std::string& type,
          std::uint64_t size, std::string& error) {
  if (const int result = start_service()) { error = refusal("The console's downloader did not start.", result); return -1; }
  int user = -1;
  sceUserServiceGetForegroundUser(&user);
  DownloadParamEx params{};
  params.param.user_id = user;
  params.param.entitlement_type = 5;
  params.param.id = content_id.c_str();
  params.param.content_url = url.c_str();
  params.param.content_name = name.empty() ? content_id.c_str() : name.c_str();
  params.param.icon_path = "";
  params.param.playgo_scenario_id = "0";
  params.param.option = kDisableCdnQueryParam;
  params.param.package_type = type.c_str();
  params.param.package_sub_type = "";
  params.param.package_size = size;
  // The link's shape for the log: its scheme, host, path length and whether it has a query (never the path or query,
  // which carry a provider's token).
  const std::size_t scheme_end = url.find("://");
  const std::size_t host_from = scheme_end == std::string::npos ? 0 : scheme_end + 3;
  const std::size_t host_end = std::min(url.find_first_of("/?#", host_from), url.size());
  const std::size_t query = url.find('?', host_end);
  const std::string shape = url.substr(0, host_end) + " (path " + std::to_string((query == std::string::npos ? url.size() : query) - host_end) +
                            " characters" + (query == std::string::npos ? "" : ", with a query") + ")";
  // PS4 Beta 4: the console refused a TorBox link outright (0x8099006a) where flatz's remote installer's plain http
  // links go in. Until it is known what it objects to, the same link is tried without the CDN option, then over http,
  // each attempt logged; the first the console takes is the task.
  struct Attempt { const char* what; std::int32_t option; bool plain; };
  static constexpr Attempt kAttempts[] = {{"as it is", kDisableCdnQueryParam, false}, {"without the CDN option", 0, false},
                                          {"over http", kDisableCdnQueryParam, true}};
  int task = -1, result = -1, start = 0;
  for (const Attempt& attempt : kAttempts) {
    const bool https = url.rfind("https://", 0) == 0;
    if (attempt.plain && !https) continue;
    const std::string link = attempt.plain ? "http://" + url.substr(8) : url;
    params.param.content_url = link.c_str();
    params.param.option = attempt.option;
    task = -1;
    start = 0;
    {
      Lifted lifted;
      result = sceBgftServiceIntDownloadRegisterTaskByStorageEx(&params, &task);
      if (!result) start = sceBgftServiceDownloadStartTask(task);
    }
    ps4_log::write("[PS4-REACT] packages: %s (%s, %llu bytes) from %s, %s: registered 0x%08x, task %d, start 0x%08x", content_id.c_str(),
                   type.c_str(), static_cast<unsigned long long>(size), shape.c_str(), attempt.what, static_cast<unsigned>(result), task,
                   static_cast<unsigned>(start));
    const auto said = static_cast<std::uint32_t>(result);
    if (!result || said == kInstalled || said == kInstalledToo || said == kInstalling) break;
  }
  const auto code = static_cast<std::uint32_t>(result);
  if (code == kInstalled || code == kInstalledToo) return -2;
  if (code == kInstalling) { error = refusal("The PS4 already has this in Notifications, Downloads.", result); return -1; }
  if (result) { error = refusal("The console's downloader refused the link.", result); return -1; }
  if (start) { error = refusal("The console's downloader did not start it.", start); return -1; }
  return task;
}

// A task `fetch` registered: false when the console no longer lists it (finished and gone, or deleted there).
bool progress(int task, std::uint64_t& transferred, std::uint64_t& length, int& error) {
  Progress p{};
  int result = sceBgftServiceDownloadGetProgress(task, &p);
  if (result) {
    Lifted lifted;
    result = sceBgftServiceDownloadGetProgress(task, &p);
  }
  if (result) return false;
  transferred = p.transferred;
  length = p.length;
  error = p.error;
  return true;
}

// The PS4 won't install a package over the app it belongs to (0x80990088), and the app can't remove itself and live
// to install the new one. The background service (JOBE00002, a program of its own) can: it waits for the app to
// close, has the console replace it, follows the install and opens the app again (POST /v1/update).
int service_request(const std::string& method, const std::string& path, const std::string& body, std::string& reply) {
  reply.clear();
  return service::loopback(method.c_str(), path.c_str(), reply, body);
}

std::string update_self(const std::string& path, const std::string& name, bool relaunch, const std::string& done_text,
                        const std::string& failed_text) {
  const auto quoted = [](const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
      if (c == '"' || c == '\\') out += '\\', out += c;
      else if (static_cast<unsigned char>(c) < 0x20) out += ' ';
      else out += c;
    }
    return out + "\"";
  };
  const std::string request = "{\"package\":" + quoted(path) + ",\"name\":" + quoted(name) + ",\"relaunch\":" +
                              (relaunch ? "true" : "false") + ",\"done\":" + quoted(done_text) + ",\"failed\":" + quoted(failed_text) + "}";
  std::string body;
  const int status = service::loopback("POST", "/v1/update", body, request);
  ps4_log::write("[PS4-REACT] packages: update %s handed to the service: %d %s", path.c_str(), status, body.c_str());
  if (status == 200) return {};
  if (!status) return "Jobee'sLair's background service isn't running. Restart the PS4, open Jobee'sLair and try again.";
  const std::size_t key = body.find("\"error\":\"");
  const std::size_t end = key == std::string::npos ? key : body.find('"', key + 9);
  return end == std::string::npos ? "The background service refused the update (" + std::to_string(status) + ")." : body.substr(key + 9, end - key - 9);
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
