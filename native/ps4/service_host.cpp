// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// The PS4's background service, JOBE00002: Jobee'sLair's unpacker, a program of its own (not part of this app or of
// PS5 React, and not linked into either) that runs as a system daemon, so it keeps working while a game plays. The
// app carries a build of it in /app0/service (unpacker.bin and unpacker.build, put there by tools/build_ps4.py
// --service), puts that in /system/vsh/app/JOBE00002 when the one there is missing or another build, starts it, and
// talks to it over loopback HTTP alone (127.0.0.1:9095). A package built without a service skips all of this.
//
// The install is the one PS4 homebrew daemons use (Itemzflow's; TurboDL's, MIT, github.com/regalstreak/turbodl, whose
// steps this follows): lifted (goldhen.hpp), /system remounted writable for the copy and read-only again right after,
// the daemon's param.sfo copied from the system's own NPXS21007, and the daemon launched with sceLncUtilLaunchApp.
// Its first step only checks it runs: the app logs what the service answers.
#include "service_host.hpp"
#include "goldhen.hpp"
#include "ps4_log.hpp"
#include "worker_thread.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>

extern "C" {
struct LncAppParam {
  std::uint32_t size, user_id, app_opt;
  std::uint64_t crash_report;
  std::int32_t check_flag;
};
int sceLncUtilInitialize(void);
std::uint32_t sceLncUtilLaunchApp(const char* title_id, const char* argv[], LncAppParam* param);
int sceLncUtilGetAppId(const char* title_id);
int sceLncUtilKillApp(std::uint32_t app_id);
}

namespace service {
namespace {
constexpr const char* kTitle = "JOBE00002";
constexpr const char* kStockSfo = "/system/vsh/app/NPXS21007/sce_sys/param.sfo";
#define kServiceDir "/data/JobeesLair-service"
constexpr int kPort = 9095;

WorkerThread worker;
std::atomic<bool> stopping{false};

std::string read_file(const char* path) {
  const int fd = ::open(path, O_RDONLY);
  if (fd < 0) return {};
  std::string bytes;
  char chunk[65536];
  ssize_t got;
  while ((got = ::read(fd, chunk, sizeof chunk)) > 0) bytes.append(chunk, static_cast<std::size_t>(got));
  ::close(fd);
  return bytes;
}

bool write_file(const std::string& path, const std::string& bytes) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0777);
  if (fd < 0) return false;
  std::size_t done = 0;
  while (done < bytes.size()) {
    const ssize_t wrote = ::write(fd, bytes.data() + done, bytes.size() - done);
    if (wrote <= 0) break;
    done += static_cast<std::size_t>(wrote);
  }
  const bool whole = done == bytes.size() && ::fsync(fd) == 0;
  return ::close(fd) == 0 && whole;
}

// The service's answer to one request on 127.0.0.1:9095: its HTTP status (0 when nothing answers) and body.
} // namespace

int loopback(const char* method, const char* path, std::string& body, const std::string& request_body) {
  body.clear();
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  timeval timeout{3, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(kPort);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int status = 0;
  if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0) {
    char head[256];
    const int n = std::snprintf(head, sizeof head, "%s %s HTTP/1.0\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                                "Content-Length: %zu\r\n\r\n", method, path, request_body.size());
    const std::string request = std::string(head, static_cast<std::size_t>(n)) + request_body;
    if (::write(fd, request.data(), request.size()) == static_cast<ssize_t>(request.size())) {
      std::string answer;
      char chunk[4096];
      ssize_t got;
      while (answer.size() < 65536 && (got = ::read(fd, chunk, sizeof chunk)) > 0) answer.append(chunk, static_cast<std::size_t>(got));
      if (std::sscanf(answer.c_str(), "HTTP/%*s %d", &status) != 1) status = 0;
      const std::size_t split = answer.find("\r\n\r\n");
      if (split != std::string::npos) body = answer.substr(split + 4);
    }
  }
  ::close(fd);
  return status;
}

namespace {
// The build the running service says it is, or "" when none answers.
std::string running_build() {
  std::string body;
  if (loopback("GET", "/v1/version", body) != 200) return {};
  const std::size_t key = body.find("\"build\":\"");
  if (key == std::string::npos) return "?";
  const std::size_t start = key + 9, end = body.find('"', start);
  return end == std::string::npos ? "?" : body.substr(start, end - start);
}

// Waits up to `ms` for the running build to be `want` ("" for none). False when it was not, or the app is closing.
bool wait_for(const std::string& want, int ms) {
  for (int waited = 0; waited < ms && !stopping; waited += 250) {
    if (running_build() == want) return true;
    usleep(250 * 1000);
  }
  return !stopping && running_build() == want;
}

// /system writable (or read-only again): FreeBSD's nmount with the system partition's own options. Lifted only.
int remount_system(bool writable) {
  const char* options[][2] = {{"fstype", "exfatfs"}, {"fspath", "/system"}, {"from", "/dev/da0x4.crypt"}, {"large", "yes"},
                              {"timezone", "static"}, {"async", ""}, {"ignoreacl", ""}, {"dirmask", "511"}, {"mask", "511"}};
  iovec iov[2 * (sizeof options / sizeof options[0])];
  unsigned count = 0;
  for (const auto& [key, value] : options) {
    iov[count++] = {const_cast<char*>(key), std::strlen(key) + 1};
    iov[count++] = {const_cast<char*>(value), std::strlen(value) + 1};
  }
  const std::uint64_t kUpdate = 0x10000, kReadOnly = 1;
  const int result = goldhen::nmount(iov, count, kUpdate | (writable ? 0 : kReadOnly));
  ps4_log::write("[PS4-REACT] service: /system %s %s (%d)", writable ? "writable" : "read-only", result ? "FAILED" : "ok", result);
  return result;
}

// A daemon's process as the system knows it (0x60xxxxxx), or 0 when there is none.
std::uint32_t process(const char* title = kTitle) {
  const std::uint32_t id = static_cast<std::uint32_t>(sceLncUtilGetAppId(title));
  return (id & ~0xFFFFFFu) == 0x60000000u ? id : 0;
}

// Asks the system to end the service's process, waiting at most `ms`. KillApp can hang on a process that is itself
// stuck (TurboDL's finding), so it is asked from a thread of its own that is left behind if it does.
void end_process(int ms, const char* title = kTitle) {
  const std::uint32_t id = process(title);
  if (!id) return;
  ps4_log::write("[PS4-REACT] service: ending the process of %s, 0x%08x", title, id);
  std::thread([id] { sceLncUtilKillApp(id); }).detach();
  for (int waited = 0; waited < ms && process(title); waited += 100) usleep(100 * 1000);
  ps4_log::write("[PS4-REACT] service: %s's process %s", title, process(title) ? "still there" : "ended");
}

// Puts the daemon's files in place: lifted, /system writable for as short as it can be. False when anything failed.
bool install(const std::string& binary, const char* title = kTitle) {
  const std::string dir = std::string("/system/vsh/app/") + title;
  const std::string eboot = dir + "/eboot.bin", sfo = dir + "/sce_sys/param.sfo";
  const bool same = read_file(eboot.c_str()) == binary;
  const bool has_sfo = !read_file(sfo.c_str()).empty();
  if (same && has_sfo) return true;
  const std::string stock = has_sfo ? std::string() : read_file(kStockSfo);
  if (!has_sfo && stock.empty()) {
    ps4_log::write("[PS4-REACT] service: the system's daemon param.sfo (NPXS21007) could not be read");
    return false;
  }
  if (remount_system(true) != 0) return false;
  ::mkdir(dir.c_str(), 0777);
  ::mkdir((dir + "/sce_sys").c_str(), 0777);
  bool ok = true;
  if (!same) {
    // Written in place. After the first remount of a boot this console's /system refuses renames and removals (errno
    // 30, read-only) while it still takes writes, so a copy beside it can't take its name. A running copy keeps its
    // file busy: its process is ended first.
    ok = write_file(eboot, binary);
    if (!ok) {
      ps4_log::write("[PS4-REACT] service: eboot.bin not written (errno %d)", errno);
      end_process(3000, title);
      ok = write_file(eboot, binary);
    }
  }
  if (ok && !has_sfo) ok = write_file(sfo, stock);
  remount_system(false);
  ps4_log::write("[PS4-REACT] service: files %s in %s", ok ? "put" : "NOT put", dir.c_str());
  return ok;
}

void ensure() {
  const std::string binary = read_file("/app0/service/unpacker.bin");
  std::string build = read_file("/app0/service/unpacker.build");
  while (!build.empty() && (build.back() == '\n' || build.back() == '\r' || build.back() == ' ')) build.pop_back();
  if (binary.empty() || build.empty()) {
    ps4_log::write("[PS4-REACT] service: none in this package");
    return;
  }
  const std::string now = running_build();
  if (now == build) {
    ps4_log::write("[PS4-REACT] service: running, build %s", build.c_str());
    return;
  }
  if (!now.empty()) {
    ps4_log::write("[PS4-REACT] service: build %s running, %s carried: asking it to quit", now.c_str(), build.c_str());
    std::string body;
    // One unpacking says no (409): it keeps its build until the app opens with nothing unpacking, rather than lose a
    // game's unpacking to the update.
    if (loopback("POST", "/v1/quit", body) == 409) {
      ps4_log::write("[PS4-REACT] service: it is unpacking, so build %s stays for now", now.c_str());
      return;
    }
    if (!wait_for("", 8000)) ps4_log::write("[PS4-REACT] service: the old build did not quit");
  }
  if (stopping) return;
  {
    goldhen::Lifted lifted;
    if (!lifted.lifted()) {
      ps4_log::write("[PS4-REACT] service: GoldHEN did not lift the app: not installed");
      return;
    }
    if (!install(binary)) return;
    sceLncUtilInitialize();
    LncAppParam param{sizeof(LncAppParam), 0xFFFFFFFFu, 0, 0, 2 /* skip the system update check */};
    const std::uint32_t launched = sceLncUtilLaunchApp(kTitle, nullptr, &param);
    ps4_log::write("[PS4-REACT] service: launch %s 0x%08x", kTitle, launched);
  }
  if (wait_for(build, 20000)) {
    ps4_log::write("[PS4-REACT] service: up, build %s", build.c_str());
    return;
  }
  // How far it got: the process the system knows by its title (0x60xxxxxx while alive), and the service's own first
  // marks (boot.txt: "loaded" before anything else of it runs, "main" once its own code starts).
  std::string marks = read_file(kServiceDir "/boot.txt");
  for (char& c : marks) if (c == '\n') c = ' ';
  ps4_log::write("[PS4-REACT] service: did not answer (running: \"%s\", process 0x%08x, marks \"%s\")", running_build().c_str(),
                 static_cast<unsigned>(sceLncUtilGetAppId(kTitle)), marks.c_str());
}
} // namespace

void start() {
  stopping = false;
  // After the store is up: the first screens get the console to themselves.
  worker.start([] {
    for (int waited = 0; waited < 8000 && !stopping; waited += 100) usleep(100 * 1000);
    if (!stopping) ensure();
  }, 256 * 1024);
}

void stop() {
  stopping = true;
  worker.join();
}
} // namespace service
