// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
#include "host_api.hpp"
#include "packages.hpp"
#include <algorithm>
#include <climits>
#include <cstring>

namespace {
// The installer runs with every right, so it takes only a plainly written .pkg or .fpkg on a drive.
bool package_path(JSContext* ctx, JSValueConst value, std::string& out) {
  if (!JS_IsString(value)) return false;
  std::size_t length = 0;
  const char* input = JS_ToCStringLen(ctx, &length, value);
  if (!input) return false;
  char resolved[PATH_MAX];
  const bool package = (length > 4 && !std::strcmp(input + length - 4, ".pkg")) || (length > 5 && !std::strcmp(input + length - 5, ".fpkg"));
  const bool ok = package && length < PATH_MAX && !std::memchr(input, 0, length) &&
                  !std::strstr(input, "/../") && host::resolve_path(input, resolved, sizeof resolved) &&
                  (!std::strncmp(resolved, "/data/", 6) || !std::strncmp(resolved, "/mnt/usb", 8) || !std::strncmp(resolved, "/mnt/ext", 8));
  if (ok) out = resolved;
  JS_FreeCString(ctx, input);
  return ok;
}
JSValue install(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  std::string path;
  if (argc < 1 || !package_path(ctx, argv[0], path))
    return JS_ThrowTypeError(ctx, "packages.install: expected a .pkg or .fpkg path under /data, /mnt/usb or /mnt/ext");
  std::string name;
  if (argc > 1 && JS_IsString(argv[1])) {
    const char* value = JS_ToCString(ctx, argv[1]);
    if (value) { name = value; JS_FreeCString(ctx, value); }
  }
  if (name.find('\n') != std::string::npos || name.size() > 200) return JS_ThrowTypeError(ctx, "packages.install: name must be one line of at most 200 bytes");
  std::string error;
  const auto id = packages::install(std::move(path), std::move(name), error);
  if (!id) return JS_ThrowPlainError(ctx, "packages.install: %s", error.c_str());
  return JS_NewUint32(ctx, id);
}
JSValue cancel(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  std::uint32_t id = 0;
  if (!argc || JS_ToUint32(ctx, &id, argv[0])) return JS_ThrowTypeError(ctx, "packages.cancel: expected task id");
  packages::cancel(id);
  return JS_UNDEFINED;
}
JSValue poll(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  JSValue out = JS_NewArray(ctx);
  std::uint32_t index = 0;
  for (const auto& snapshot : packages::poll()) {
    JSValue item = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, item, "id", JS_NewUint32(ctx, snapshot.id));
    JS_SetPropertyStr(ctx, item, "state", JS_NewString(ctx, snapshot.state.c_str()));
    JS_SetPropertyStr(ctx, item, "error", JS_NewString(ctx, snapshot.error.c_str()));
    JS_SetPropertyStr(ctx, item, "contentId", JS_NewString(ctx, snapshot.content_id.c_str()));
    JS_SetPropertyStr(ctx, item, "status", JS_NewString(ctx, snapshot.status.c_str()));
    JS_SetPropertyStr(ctx, item, "written", JS_NewFloat64(ctx, static_cast<double>(snapshot.written)));
    JS_SetPropertyStr(ctx, item, "total", snapshot.total ? JS_NewFloat64(ctx, static_cast<double>(snapshot.total)) : JS_NULL);
    JS_SetPropertyUint32(ctx, out, index++, item);
  }
  return out;
}
#if defined(ORBIS)
// PS4: installed(["CUSA00000", ...], "game"?) -> {CUSA00000: true | false} for the titles asked, or null when the
// console won't say. Only plain title IDs: each becomes a path. With "game", only the game itself counts, not an
// update or listing of it.
JSValue installed(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (!argc || !JS_IsArray(argv[0])) return JS_ThrowTypeError(ctx, "packages.installed: expected an array of title IDs");
  std::vector<std::string> titles;
  for (std::uint32_t i = 0; i < 256; ++i) {
    JSValue item = JS_GetPropertyUint32(ctx, argv[0], i);
    if (JS_IsUndefined(item)) break;
    const char* value = JS_IsString(item) ? JS_ToCString(ctx, item) : nullptr;
    JS_FreeValue(ctx, item);
    if (!value) return JS_ThrowTypeError(ctx, "packages.installed: expected an array of title IDs");
    std::string title = value;
    JS_FreeCString(ctx, value);
    const bool plain = title.size() == 9 && std::all_of(title.begin(), title.begin() + 4, [](char c) { return c >= 'A' && c <= 'Z'; }) &&
                       std::all_of(title.begin() + 4, title.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!plain) return JS_ThrowTypeError(ctx, "packages.installed: %s is not a title ID", title.c_str());
    titles.push_back(std::move(title));
  }
  bool games_only = false;
  if (argc > 1 && JS_IsString(argv[1])) {
    const char* only = JS_ToCString(ctx, argv[1]);
    if (!only) return JS_EXCEPTION;
    games_only = !std::strcmp(only, "game");
    JS_FreeCString(ctx, only);
  }
  bool known = false;
  const std::vector<bool> found = packages::installed(titles, known, games_only);
  if (!known) return JS_NULL;
  JSValue out = JS_NewObject(ctx);
  for (std::size_t i = 0; i < titles.size(); ++i) JS_SetPropertyStr(ctx, out, titles[i].c_str(), JS_NewBool(ctx, found[i]));
  return out;
}
// A string property of `object`, or empty.
std::string text_of(JSContext* ctx, JSValueConst object, const char* key) {
  JSValue value = JS_GetPropertyStr(ctx, object, key);
  std::string out;
  if (JS_IsString(value)) {
    if (const char* chars = JS_ToCString(ctx, value)) { out = chars; JS_FreeCString(ctx, chars); }
  }
  JS_FreeValue(ctx, value);
  return out;
}
// PS4 Beta 4: fetch({url, name, contentId, type, size}) -> the console's task number, or -2 when the console already
// has the title. Only an http(s) address of one line, a content ID as packages write them, one of the package types
// the console's downloader takes for a whole title, and a size.
JSValue fetch(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (!argc || !JS_IsObject(argv[0])) return JS_ThrowTypeError(ctx, "packages.fetch: expected {url, name, contentId, type, size}");
  const std::string url = text_of(ctx, argv[0], "url"), name = text_of(ctx, argv[0], "name");
  const std::string content_id = text_of(ctx, argv[0], "contentId"), type = text_of(ctx, argv[0], "type");
  double size = 0;
  JSValue sized = JS_GetPropertyStr(ctx, argv[0], "size");
  const bool numeric = JS_IsNumber(sized) && !JS_ToFloat64(ctx, &size, sized);
  JS_FreeValue(ctx, sized);
  const bool web = (url.starts_with("https://") || url.starts_with("http://")) && url.size() < 2048 &&
                   std::none_of(url.begin(), url.end(), [](char c) { return c <= ' ' || c == 0x7f; });
  const bool id = content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_' && content_id[19] == '-' &&
                  std::all_of(content_id.begin(), content_id.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; });
  if (!web) return JS_ThrowTypeError(ctx, "packages.fetch: expected an http(s) address");
  if (!id) return JS_ThrowTypeError(ctx, "packages.fetch: %s is not a content ID", content_id.c_str());
  if (type != "PS4GD" && type != "PS4AC" && type != "PS4AL") return JS_ThrowTypeError(ctx, "packages.fetch: type must be PS4GD, PS4AC or PS4AL");
  if (!numeric || size < 1 || size > 9.0e15) return JS_ThrowTypeError(ctx, "packages.fetch: expected the package's size");
  if (name.find('\n') != std::string::npos || name.size() > 200) return JS_ThrowTypeError(ctx, "packages.fetch: name must be one line of at most 200 bytes");
  std::string error;
  const int task = packages::fetch(url, name, content_id, type, static_cast<std::uint64_t>(size), error);
  if (task == -1) return JS_ThrowPlainError(ctx, "packages.fetch: %s", error.c_str());
  return JS_NewInt32(ctx, task);
}
// PS4 Beta 4: updateSelf({path, name, relaunch, done, failed}) -> "" once the background service has taken
// Jobee'sLair's own package to install when the app closes, else why not. `done` and `failed`: the console
// notifications' texts, in the app's language.
JSValue update_self(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  if (!argc || !JS_IsObject(argv[0])) return JS_ThrowTypeError(ctx, "packages.updateSelf: expected {path, name, relaunch, done, failed}");
  // PS4 Beta 4: the app names its files by its sandbox's paths (/download0/...); the service is handed the real one
  // (/data/ps5-react/JOBE00001/...). Beta 4's test builds 3 to 7 checked the app's own name, refused every update,
  // and the Files tab's Install did nothing at all.
  const std::string asked = text_of(ctx, argv[0], "path");
  char resolved[PATH_MAX];
  const bool mapped = asked.size() < PATH_MAX && asked.find("..") == std::string::npos && host::resolve_path(asked.c_str(), resolved, sizeof resolved);
  const std::string path = mapped ? std::string(resolved) : std::string();
  if (!path.starts_with("/data/") || !path.ends_with(".pkg"))
    return JS_ThrowTypeError(ctx, "packages.updateSelf: expected a package under /data");
  JSValue again = JS_GetPropertyStr(ctx, argv[0], "relaunch");
  const bool relaunch = JS_ToBool(ctx, again) > 0;
  JS_FreeValue(ctx, again);
  const std::string reason = packages::update_self(path, text_of(ctx, argv[0], "name"), relaunch, text_of(ctx, argv[0], "done"),
                                                   text_of(ctx, argv[0], "failed"));
  return JS_NewStringLen(ctx, reason.data(), reason.size());
}
// PS4 test build 9: service(method, path, body) -> {status, body}: the background service's downloads, /v1/fetch
// requests only (GET or POST); status 0 when the service doesn't answer.
std::string text_value(JSContext* ctx, JSValueConst value) {
  std::string out;
  if (const char* chars = JS_ToCString(ctx, value)) {
    out = chars;
    JS_FreeCString(ctx, chars);
  }
  return out;
}
JSValue service(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  const std::string method = argc > 0 && JS_IsString(argv[0]) ? text_value(ctx, argv[0]) : std::string();
  const std::string path = argc > 1 && JS_IsString(argv[1]) ? text_value(ctx, argv[1]) : std::string();
  const std::string body = argc > 2 && JS_IsString(argv[2]) ? text_value(ctx, argv[2]) : std::string();
  if ((method != "GET" && method != "POST") || !path.starts_with("/v1/fetch") || path.size() > 64 || body.size() > 8000 ||
      std::any_of(path.begin(), path.end(), [](char c) { return c <= ' ' || c == 0x7f; }))
    return JS_ThrowTypeError(ctx, "packages.service: expected GET or POST of a /v1/fetch path, and a body of at most 8000 bytes");
  std::string reply;
  const int status = packages::service_request(method, path, body, reply);
  JSValue out = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, out, "status", JS_NewInt32(ctx, status));
  JS_SetPropertyStr(ctx, out, "body", JS_NewStringLen(ctx, reply.data(), reply.size()));
  return out;
}
// realPath(path) -> the real path of an app path (/download0/... -> /data/ps5-react/JOBE00001/...), or null.
JSValue real_path(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  const std::string asked = argc > 0 && JS_IsString(argv[0]) ? text_value(ctx, argv[0]) : std::string();
  char resolved[PATH_MAX];
  if (asked.empty() || asked.size() >= PATH_MAX || asked.find("..") != std::string::npos || !host::resolve_path(asked.c_str(), resolved, sizeof resolved))
    return JS_NULL;
  return JS_NewString(ctx, resolved);
}
// progress(task) -> {transferred, length, error}, or null once the console no longer lists the task.
JSValue progress(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
  int task = -1;
  if (!argc || JS_ToInt32(ctx, &task, argv[0]) || task < 0) return JS_ThrowTypeError(ctx, "packages.progress: expected a task number");
  std::uint64_t transferred = 0, length = 0;
  int error = 0;
  if (!packages::progress(task, transferred, length, error)) return JS_NULL;
  JSValue out = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, out, "transferred", JS_NewFloat64(ctx, static_cast<double>(transferred)));
  JS_SetPropertyStr(ctx, out, "length", JS_NewFloat64(ctx, static_cast<double>(length)));
  JS_SetPropertyStr(ctx, out, "error", JS_NewUint32(ctx, static_cast<std::uint32_t>(error)));
  return out;
}
#endif
}

JSValue ps5_react_package_api(JSContext* ctx) {
  JSValue api = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, api, "install", JS_NewCFunction(ctx, install, "install", 2));
  JS_SetPropertyStr(ctx, api, "cancel", JS_NewCFunction(ctx, cancel, "cancel", 1));
  JS_SetPropertyStr(ctx, api, "poll", JS_NewCFunction(ctx, poll, "poll", 0));
#if defined(ORBIS)
  JS_SetPropertyStr(ctx, api, "installed", JS_NewCFunction(ctx, installed, "installed", 2));
  JS_SetPropertyStr(ctx, api, "fetch", JS_NewCFunction(ctx, fetch, "fetch", 1));
  JS_SetPropertyStr(ctx, api, "progress", JS_NewCFunction(ctx, progress, "progress", 1));
  JS_SetPropertyStr(ctx, api, "updateSelf", JS_NewCFunction(ctx, update_self, "updateSelf", 1));
  JS_SetPropertyStr(ctx, api, "service", JS_NewCFunction(ctx, service, "service", 3));
  JS_SetPropertyStr(ctx, api, "realPath", JS_NewCFunction(ctx, real_path, "realPath", 1));
#endif
  return api;
}
