// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// Archives on the PS4 (the runtime's Archives.extract, inspect, cancel and poll, as native/shared/archive_api.cpp gives
// them on the PS5): the unpacking is done by the console's background service (service_host.hpp), a separate program
// that runs outside the app's sandbox, asked over loopback HTTP. Each extraction is a task on a thread of its own here:
// it waits for the service, follows an unpack the service is already running for the same archive (the app opened
// again while it ran), else asks for one (and waits while the service unpacks another), then reads its progress until
// it ends, and lists what was written. RAR, 7z and ZIP (a set of numbered pieces from its .001 too).
#include "host_api.hpp"
#include "ps4_log.hpp"
#include "service_host.hpp"
#include "worker_thread.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

#ifndef PS4_REACT_TITLE
#define PS4_REACT_TITLE ""
#endif

namespace {
struct Task {
  std::uint32_t id = 0;
  std::string archive, destination, password;  // the archive and folder as the app sees them
  bool has_password = false;
  std::atomic<bool> cancel{false};
  std::mutex mutex;  // the fields below
  std::string state = "queued", error;
  double written = 0, total = 0;
  std::vector<std::string> artifacts;
  WorkerThread worker;
};
std::mutex guard;
std::vector<std::shared_ptr<Task>> tasks;
std::uint32_t next_id = 1;
// The app closing: every task stops following its unpack at once (the service goes on with it).
std::atomic<bool> closing{false};

bool terminal(const std::string& state) { return state == "completed" || state == "failed" || state == "cancelled"; }

void finish(Task& task, const char* state, const std::string& error = {}) {
  std::lock_guard lock(task.mutex);
  task.state = state;
  task.error = error;
}

std::string escaped(const std::string& text) {
  std::string out;
  for (const unsigned char c : text) {
    if (c == '"' || c == '\\') out += '\\', out += static_cast<char>(c);
    else if (c < 0x20) {
      char code[8];
      std::snprintf(code, sizeof code, "\\u%04x", c);
      out += code;
    } else out += static_cast<char>(c);
  }
  return out;
}

// A string value of the service's flat JSON answers ("" when missing); its escapes as json.c writes them.
std::string string_value(const std::string& body, const char* key) {
  const std::string quoted = std::string("\"") + key + "\":\"";
  const std::size_t at = body.find(quoted);
  if (at == std::string::npos) return {};
  std::string out;
  for (std::size_t i = at + quoted.size(); i < body.size() && body[i] != '"'; ++i) {
    if (body[i] != '\\' || i + 1 >= body.size()) {
      out += body[i];
      continue;
    }
    const char next = body[++i];
    if (next == 'u' && i + 4 < body.size()) {
      out += static_cast<char>(std::strtol(body.substr(i + 1, 4).c_str(), nullptr, 16));
      i += 4;
    } else out += next == 'n' ? '\n' : next == 't' ? '\t' : next;
  }
  return out;
}

double number_value(const std::string& body, const char* key) {
  const std::string quoted = std::string("\"") + key + "\":";
  const std::size_t at = body.find(quoted);
  return at == std::string::npos ? 0 : std::strtod(body.c_str() + at + quoted.size(), nullptr);
}

// Every file under `folder`, relative to it, as the PS5's extraction lists its artifacts.
void list_files(const std::string& folder, const std::string& prefix, std::vector<std::string>& out, int depth = 0) {
  DIR* dir = depth < 32 ? ::opendir((folder + (prefix.empty() ? "" : "/" + prefix)).c_str()) : nullptr;
  if (!dir) return;
  while (dirent* entry = ::readdir(dir)) {
    if (!std::strcmp(entry->d_name, ".") || !std::strcmp(entry->d_name, "..")) continue;
    const std::string name = prefix.empty() ? entry->d_name : prefix + "/" + entry->d_name;
    if (entry->d_type == DT_DIR) list_files(folder, name, out, depth + 1);
    else if (entry->d_type == DT_REG) out.push_back(name);
  }
  ::closedir(dir);
}

// Waits while the task may go on; false once it is cancelled or the app is closing.
bool pause_ms(Task& task, int ms) {
  for (int waited = 0; waited < ms; waited += 50) {
    if (task.cancel || closing) return false;
    usleep(50 * 1000);
  }
  return !task.cancel && !closing;
}

void run(Task& task) {
  std::string body;
  // The service starts a few seconds after the app, and installs itself the first time.
  int waited = 0;
  while (service::loopback("GET", "/v1/version", body) != 200) {
    if ((waited += 1000) > 90000) {
      return finish(task, "failed", "The PS4's unpacker is not running (it needs GoldHEN). Close Jobee'sLair, open it again, then retry.");
    }
    if (!pause_ms(task, 1000)) return finish(task, "cancelled");
  }
  // One already running (or just finished) for this archive: followed, not asked for twice.
  unsigned job = 0;
  if (service::loopback("GET", "/v1/jobs/current", body) == 200 && string_value(body, "archive") == task.archive) {
    const std::string state = string_value(body, "state");
    if (state == "unpacking" || (state == "done" && ::access(task.destination.c_str(), F_OK) == 0)) {
      job = static_cast<unsigned>(number_value(body, "id"));
      ps4_log::write("[PS4-REACT] archives: following the service's unpack %u (%s)", job, state.c_str());
    }
  }
  const std::string request = "{\"archive\":\"" + escaped(task.archive) + "\",\"dest\":\"" + escaped(task.destination) +
                              "\",\"deleteArchive\":false,\"sandbox\":\"" PS4_REACT_TITLE "\"" +
                              (task.has_password ? ",\"password\":\"" + escaped(task.password) + "\"" : "") + "}";
  bool told_busy = false;
  while (!job) {
    const int status = service::loopback("POST", "/v1/unpack", body, request);
    if (status == 200) {
      job = static_cast<unsigned>(number_value(body, "id"));
      break;
    }
    if (status != 409) {
      const std::string why = string_value(body, "error");
      return finish(task, "failed", "The PS4's unpacker refused it: " + (why.empty() ? "no answer" : why));
    }
    // Unpacking another: this one waits its turn.
    if (!told_busy) ps4_log::write("[PS4-REACT] archives: the service is unpacking another; waiting");
    told_busy = true;
    if (!pause_ms(task, 2000)) return finish(task, "cancelled");
  }
  if (!job) return finish(task, "failed", "The PS4's unpacker gave no job.");
  ps4_log::write("[PS4-REACT] archives: task %u is the service's unpack %u", task.id, job);
  {
    std::lock_guard lock(task.mutex);
    task.state = "running";
  }
  const std::string path = "/v1/jobs/" + std::to_string(job);
  bool asked_to_stop = false;
  int silent_ms = 0;
  for (;;) {
    if (closing) return finish(task, "cancelled");
    if (task.cancel && !asked_to_stop) {
      service::loopback("POST", (path + "/cancel").c_str(), body);
      asked_to_stop = true;
    }
    if (service::loopback("GET", path.c_str(), body) != 200) {
      // The service gone (closed, or the console's rest mode): given half a minute to come back.
      if ((silent_ms += 300) > 30000) return finish(task, "failed", "The PS4's unpacker stopped answering. Retry the download.");
      usleep(300 * 1000);
      continue;
    }
    silent_ms = 0;
    const std::string state = string_value(body, "state");
    {
      std::lock_guard lock(task.mutex);
      task.written = number_value(body, "done");
      task.total = number_value(body, "total");
    }
    if (state == "done") {
      std::vector<std::string> files;
      list_files(task.destination, "", files);
      ps4_log::write("[PS4-REACT] archives: task %u done, %zu files", task.id, files.size());
      std::lock_guard lock(task.mutex);
      task.artifacts = std::move(files);
      task.state = "completed";
      return;
    }
    if (state == "cancelled") return finish(task, "cancelled");
    if (state == "failed") {
      const std::string error = string_value(body, "error");
      ps4_log::write("[PS4-REACT] archives: task %u failed: %s", task.id, error.c_str());
      return finish(task, "failed", error.empty() ? "The PS4's unpacker failed." : error);
    }
    usleep(300 * 1000);
  }
}

bool app_path(JSContext* ctx, JSValueConst value, std::string& out) {
  if (!JS_IsString(value)) return false;
  const char* input = JS_ToCString(ctx, value);
  if (!input) return false;
  char resolved[1024];
  const bool ok = host::resolve_path(input, resolved, sizeof resolved);
  if (ok) out = resolved;
  JS_FreeCString(ctx, input);
  return ok;
}

JSValue extract(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 3 || !JS_IsArray(argv[0])) return JS_ThrowTypeError(ctx, "archives.extract: expected sources, destination, maxBytes");
  // The service needs every volume there before it starts: a set unpacks once its last part is in (the app waits).
  if (argc > 4 && JS_ToBool(ctx, argv[4]) == 1) return JS_ThrowPlainError(ctx, "archives.extract: the PS4 unpacks a set once every part is in");
  auto task = std::make_shared<Task>();
  if (!app_path(ctx, argv[1], task->destination)) return JS_ThrowTypeError(ctx, "archives.extract: destination is not allowed");
  const JSValue first = JS_GetPropertyUint32(ctx, argv[0], 0);
  const bool ok = app_path(ctx, first, task->archive);
  JS_FreeValue(ctx, first);
  if (!ok) return JS_ThrowTypeError(ctx, "archives.extract: source path is not allowed");
  if (argc > 3 && JS_IsString(argv[3])) {
    std::size_t size = 0;
    const char* password = JS_ToCStringLen(ctx, &size, argv[3]);
    if (!password) return JS_EXCEPTION;
    task->password.assign(password, size);
    JS_FreeCString(ctx, password);
    task->has_password = !task->password.empty();
  }
  std::lock_guard lock(guard);
  task->id = next_id++;
  tasks.push_back(task);
  ps4_log::write("[PS4-REACT] archives: task %u, %s to %s%s", task->id, task->archive.c_str(), task->destination.c_str(),
                 task->has_password ? " (with a password)" : "");
  if (!task->worker.start([task] { run(*task); }, 256 * 1024)) {
    tasks.pop_back();
    return JS_ThrowPlainError(ctx, "archives.extract: no thread for the task");
  }
  return JS_NewUint32(ctx, task->id);
}

// The file's kind from its first bytes (a download in progress too): RAR, 7z and ZIP all go to the service.
// Beta 3: a PS4 package too ("\x7F" "CNT", with the title id from its content id at 0x40, as
// native/shared/archive_preflight.cpp reads it): a file the host never named (a queued debrid download) stayed a
// ".binary" the app called "not a game it can install", though it installed once renamed .pkg.
JSValue inspect(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsArray(argv[0])) return JS_ThrowTypeError(ctx, "archives.inspect: expected sources");
  std::string path;
  const JSValue first = JS_GetPropertyUint32(ctx, argv[0], 0);
  const bool ok = app_path(ctx, first, path);
  JS_FreeValue(ctx, first);
  if (!ok) return JS_ThrowTypeError(ctx, "archives.inspect: source path is not allowed");
  unsigned char head[0x7C] = {};
  const int fd = ::open(path.c_str(), O_RDONLY);
  ssize_t got = 0;
  while (fd >= 0 && got < static_cast<ssize_t>(sizeof head)) {
    const ssize_t n = ::read(fd, head + got, sizeof head - static_cast<std::size_t>(got));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    got += n;
  }
  if (fd >= 0) ::close(fd);
  const char *kind = "";
  const char* refusal = "";
  std::string title;
  // What a package is for, from its header (big-endian, as LibOrbisPkg reads it): its content type at 0x74 (0x1A a
  // game, which Jobee'sLair's own package shows; 0x1B an add-on, 0x1C an add-on's license) and its flags at 0x78 (a
  // patch's: first 0x00100000, later ones 0x40000000). A file's name can't say: GTA V's 1.7 MB pre-order bonus read
  // as the game, installed with no game, and waited in the console's Downloads as an add-on.
  const char* content_kind = "";
  if (got >= 7 && !std::memcmp(head, "Rar!\x1a\x07", 6)) kind = "rar";
  else if (got >= 6 && !std::memcmp(head, "7z\xbc\xaf\x27\x1c", 6)) kind = "7z";
  else if (got >= 4 && !std::memcmp(head, "PK\x03\x04", 4)) kind = "zip";
  else if (got >= 4 && !std::memcmp(head, "\x7F" "CNT", 4)) {
    kind = "pkg";
    const char* content = reinterpret_cast<const char*>(head) + 0x40;
    if (got >= 0x40 + 36 && content[6] == '-') {
      title.assign(content + 7, 9);
      const bool valid = std::all_of(title.begin(), title.begin() + 4, [](char c) { return c >= 'A' && c <= 'Z'; }) &&
                         std::all_of(title.begin() + 4, title.end(), [](char c) { return c >= '0' && c <= '9'; });
      if (!valid) title.clear();
    }
    if (got >= static_cast<ssize_t>(sizeof head)) {
      const auto u32 = [&](std::size_t at) {
        return static_cast<std::uint32_t>(head[at]) << 24 | static_cast<std::uint32_t>(head[at + 1]) << 16 |
               static_cast<std::uint32_t>(head[at + 2]) << 8 | static_cast<std::uint32_t>(head[at + 3]);
      };
      const std::uint32_t type = u32(0x74), flags = u32(0x78);
      content_kind = type == 0x1B || type == 0x1C ? "addon" : type == 0x1A ? (flags & 0x40100000u ? "patch" : "game") : "";
    }
  }
  JSValue out = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, out, "kind", JS_NewString(ctx, kind));
  JS_SetPropertyStr(ctx, out, "refusal", JS_NewString(ctx, refusal));
  JS_SetPropertyStr(ctx, out, "title", JS_NewString(ctx, title.c_str()));
  JS_SetPropertyStr(ctx, out, "content", JS_NewString(ctx, content_kind));
  return out;
}

// archives.inside(ranges, total): where a RAR keeps its package, for the app to download those bytes alone. The
// ranges read from the server ([{offset, bytes}], one character per byte) go to JoRAR in a file under the app's own
// folder ([u64 offset][u64 length][bytes]..., little-endian) with POST /v1/inspect; its answer comes back as it is:
// {kind, need, inside: {name, offset, size, crc32} | null, reason}. With JoRAR not running, no package and why.
JSValue inside(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  constexpr const char* expected = "archives.inside: expected at most 16 ranges {offset, bytes} (bytes one character per byte, 4 MiB each), and the file's size";
  const auto none = [ctx](const char* reason) {
    JSValue out = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, out, "kind", JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, out, "need", JS_NULL);
    JS_SetPropertyStr(ctx, out, "inside", JS_NULL);
    JS_SetPropertyStr(ctx, out, "reason", JS_NewString(ctx, reason));
    return out;
  };
  std::uint32_t count = 0;
  double total = 0;
  if (argc < 1 || !JS_IsArray(argv[0])) return JS_ThrowTypeError(ctx, "%s", expected);
  {
    const JSValue length = JS_GetPropertyStr(ctx, argv[0], "length");
    const int failed = JS_ToUint32(ctx, &count, length);
    JS_FreeValue(ctx, length);
    if (failed || count > 16) return JS_ThrowTypeError(ctx, "%s", expected);
  }
  if (argc > 1 && !JS_IsUndefined(argv[1]) && (JS_ToFloat64(ctx, &total, argv[1]) || total < 0 || total > 9007199254740991.0))
    return JS_ThrowTypeError(ctx, "%s", expected);
  std::string file;
  for (std::uint32_t i = 0; i < count; ++i) {
    const JSValue item = JS_GetPropertyUint32(ctx, argv[0], i);
    const JSValue offset_value = JS_GetPropertyStr(ctx, item, "offset"), bytes_value = JS_GetPropertyStr(ctx, item, "bytes");
    double offset = -1;
    std::size_t length = 0;
    const char* text = JS_IsString(bytes_value) ? JS_ToCStringLen(ctx, &length, bytes_value) : nullptr;
    std::string bytes;
    bool ok = text && JS_IsNumber(offset_value) && !JS_ToFloat64(ctx, &offset, offset_value) && offset >= 0 &&
              offset <= 9007199254740991.0;
    // One character per byte reaches C as UTF-8: 0x80 and up as two bytes.
    for (std::size_t at = 0; ok && at < length; ++at) {
      const auto lead = static_cast<unsigned char>(text[at]);
      if (lead < 0x80) bytes += static_cast<char>(lead);
      else if ((lead & 0xFE) == 0xC2 && at + 1 < length) bytes += static_cast<char>((lead & 0x03) << 6 | (static_cast<unsigned char>(text[++at]) & 0x3F));
      else ok = false;
      ok = ok && bytes.size() <= 4 * 1024 * 1024;
    }
    if (text) JS_FreeCString(ctx, text);
    JS_FreeValue(ctx, offset_value);
    JS_FreeValue(ctx, bytes_value);
    JS_FreeValue(ctx, item);
    if (!ok || bytes.empty()) return JS_ThrowTypeError(ctx, "%s", expected);
    char head[16];
    const auto put = [&head](int at, std::uint64_t value) {
      for (int b = 0; b < 8; ++b) head[at + b] = static_cast<char>(value >> (8 * b));
    };
    put(0, static_cast<std::uint64_t>(offset));
    put(8, bytes.size());
    file.append(head, sizeof head);
    file += bytes;
  }
  const std::string path = "/data/ps5-react/" PS4_REACT_TITLE "/tmp/inside.ranges";
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  bool written = fd >= 0;
  for (std::size_t done = 0; written && done < file.size();) {
    const ssize_t wrote = ::write(fd, file.data() + done, file.size() - done);
    written = wrote > 0;
    if (written) done += static_cast<std::size_t>(wrote);
  }
  if (fd >= 0) ::close(fd);
  if (!written) {
    ::unlink(path.c_str());
    return none("the ranges could not be written for the unpacker");
  }
  char body[512];
  std::snprintf(body, sizeof body, "{\"file\":\"%s\",\"total\":%.0f}", path.c_str(), total);
  std::string reply;
  const int status = service::loopback("POST", "/v1/inspect", reply, body);
  // JoRAR has read the ranges by the time it answers: they are not left behind.
  ::unlink(path.c_str());
  if (status != 200) return none("the unpacker is not running");
  const JSValue answer = JS_ParseJSON(ctx, reply.c_str(), reply.size(), "jorar");
  if (JS_IsException(answer) || !JS_IsObject(answer)) {
    JS_FreeValue(ctx, JS_GetException(ctx));
    JS_FreeValue(ctx, answer);
    return none("the unpacker's answer was not understood");
  }
  return answer;
}

// A 7z's preflight from its server: nothing to say before the first bytes (inspect refuses it then).
JSValue inspect_ranges(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  JSValue out = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, out, "kind", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, out, "refusal", JS_NewString(ctx, ""));
  JS_SetPropertyStr(ctx, out, "size", JS_NULL);
  JS_SetPropertyStr(ctx, out, "need", JS_NULL);
  return out;
}

JSValue cancel(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  std::uint32_t id = 0;
  if (!argc || JS_ToUint32(ctx, &id, argv[0])) return JS_ThrowTypeError(ctx, "archives.cancel: expected task id");
  std::lock_guard lock(guard);
  for (const auto& task : tasks)
    if (task->id == id) task->cancel = true;
  return JS_UNDEFINED;
}

JSValue poll(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  JSValue out = JS_NewArray(ctx);
  std::uint32_t index = 0;
  std::lock_guard lock(guard);
  for (auto it = tasks.begin(); it != tasks.end();) {
    Task& task = **it;
    bool ended;
    JSValue item = JS_NewObject(ctx);
    {
      std::lock_guard task_lock(task.mutex);
      ended = terminal(task.state);
      JS_SetPropertyStr(ctx, item, "id", JS_NewUint32(ctx, task.id));
      JS_SetPropertyStr(ctx, item, "state", JS_NewString(ctx, task.state.c_str()));
      JS_SetPropertyStr(ctx, item, "error", JS_NewString(ctx, task.error.c_str()));
      JS_SetPropertyStr(ctx, item, "phase", JS_NewString(ctx, ""));
      JS_SetPropertyStr(ctx, item, "synced", JS_NewFloat64(ctx, 0));
      JS_SetPropertyStr(ctx, item, "syncTotal", JS_NewFloat64(ctx, 0));
      JS_SetPropertyStr(ctx, item, "written", JS_NewFloat64(ctx, task.written));
      JS_SetPropertyStr(ctx, item, "total", task.total > 0 ? JS_NewFloat64(ctx, task.total) : JS_NULL);
      JS_SetPropertyStr(ctx, item, "entries", JS_NewFloat64(ctx, static_cast<double>(task.artifacts.size())));
      JSValue artifacts = JS_NewArray(ctx);
      std::uint32_t at = 0;
      for (const auto& path : task.artifacts) JS_SetPropertyUint32(ctx, artifacts, at++, JS_NewString(ctx, path.c_str()));
      JS_SetPropertyStr(ctx, item, "artifacts", artifacts);
    }
    JS_SetPropertyUint32(ctx, out, index++, item);
    // An ended task is said once, then let go (its thread has returned or is returning).
    if (ended) {
      task.worker.join();
      it = tasks.erase(it);
    } else {
      ++it;
    }
  }
  return out;
}
} // namespace

JSValue ps5_react_archive_api(JSContext* ctx) {
  JSValue api = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, api, "extract", JS_NewCFunction(ctx, extract, "extract", 5));
  JS_SetPropertyStr(ctx, api, "inspect", JS_NewCFunction(ctx, inspect, "inspect", 1));
  JS_SetPropertyStr(ctx, api, "inspectRanges", JS_NewCFunction(ctx, inspect_ranges, "inspectRanges", 1));
  JS_SetPropertyStr(ctx, api, "inside", JS_NewCFunction(ctx, inside, "inside", 2));
  JS_SetPropertyStr(ctx, api, "cancel", JS_NewCFunction(ctx, cancel, "cancel", 1));
  JS_SetPropertyStr(ctx, api, "poll", JS_NewCFunction(ctx, poll, "poll", 0));
  return api;
}

// The app closing: tasks stop following their unpacks (the service keeps unpacking; the app follows it again when
// it opens), within a third of a second.
extern "C" void ps4_archives_stop() {
  closing = true;
  std::vector<std::shared_ptr<Task>> left;
  {
    std::lock_guard lock(guard);
    left.swap(tasks);
  }
  for (const auto& task : left) task->worker.join();
}
