// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// Drives shared/image_loader.cpp's PS4 path (PS5_REACT_SCE_HTTP, with the curl stand-in) against server.py.
#include "image_loader.hpp"
#include "network.hpp"
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <map>
#include <string>
#include <sys/stat.h>
#include <thread>

using namespace std::chrono_literals;
static int failures = 0, passes = 0;
static void check(bool ok, const std::string& what) {
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
  ok ? ++passes : ++failures;
}

// The disk cache's file for `url` (image_loader.cpp DiskCache: an FNV-1a hash of the URL), and its size, -1 when absent.
static std::string cache_file(const std::string& directory, const std::string& url) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : url) hash = (hash ^ c) * 1099511628211ULL;
  char name[17];
  std::snprintf(name, sizeof name, "%016llx", static_cast<unsigned long long>(hash));
  return directory + "/" + name;
}
static long long file_size(const std::string& path) {
  struct stat info;
  return stat(path.c_str(), &info) == 0 ? static_cast<long long>(info.st_size) : -1;
}
// A copy an earlier launch kept, in the disk cache's format: magic, fetch time, URL size, the URL, the body.
static void plant(const std::string& directory, const std::string& url, const std::string& body) {
  struct { char magic[8]; std::int64_t fetched; std::uint32_t url_size, reserved; } header{
    {'P', '5', 'R', 'I', 'M', 'G', '0', '1'}, std::time(nullptr), static_cast<std::uint32_t>(url.size()), 0};
  std::ofstream out(cache_file(directory, url), std::ios::binary);
  out.write(reinterpret_cast<const char*>(&header), sizeof header);
  out << url << body;
}
static images::Result wait_for(std::uint32_t id) {
  images::Result got;
  for (int i = 0; i < 400 && !got.ready && !got.failed; ++i) {
    for (auto& r : images::poll([](std::uint32_t) {})) if (r.id == id) got = r;
    std::this_thread::sleep_for(20ms);
  }
  return got;
}

int main(int, char** argv) {
  const std::string base = std::string("http://127.0.0.1:") + argv[1], cache = argv[2];
  const std::string planted = base + "/img/50.png";
  plant(cache, planted, "<!doctype html><p>not a picture</p>");
  const long long planted_size = file_size(cache_file(cache, planted));
  network::start();
  check(images::start(cache), "images start");
  std::map<std::uint32_t, std::string> wanted;
  std::string error;
  images::Result result;
  for (int i = 1; i <= 20; ++i) {
    const auto id = images::load(base + "/img/" + std::to_string(i) + ".png", 40, 30, images::Fit::cover, true, result, error);
    wanted[id] = "img" + std::to_string(i);
  }
  const auto missing = images::load(base + "/img/missing.png", 40, 30, images::Fit::cover, true, result, error);
  wanted[missing] = "missing";
  // Released while its slow answer is still coming: the transfer is abandoned.
  const auto slow = images::load(base + "/img/95.png", 40, 30, images::Fit::cover, true, result, error);
  std::this_thread::sleep_for(200ms);
  images::release(slow, true);
  std::vector<std::string> warm;
  for (int i = 30; i < 40; ++i) warm.push_back(base + "/img/" + std::to_string(i) + ".png");
  images::warm(warm);
  std::map<std::uint32_t, images::Result> done;
  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (done.size() < wanted.size() && std::chrono::steady_clock::now() < deadline) {
    for (auto& r : images::poll([](std::uint32_t) {})) if (wanted.count(r.id) && (r.ready || r.failed)) done[r.id] = r;
    std::this_thread::sleep_for(20ms);
  }
  int ready = 0;
  bool sizes = true;
  for (const auto& [id, r] : done) {
    if (wanted[id] == "missing") continue;
    if (r.ready) ++ready;
    if (r.ready && (r.width > 40 || r.height > 30 || !r.pixels)) sizes = false;
  }
  check(ready == 20 && sizes, "20 pictures fetched and decoded to the box (" + std::to_string(ready) + " ready)");
  check(done.count(missing) && done[missing].failed && done[missing].error.find("HTTP 404") != std::string::npos,
        "a missing picture fails with its HTTP status (" + (done.count(missing) ? done[missing].error : std::string("no answer")) + ")");
  std::this_thread::sleep_for(2s); // the slow answer and the warm fetches finish
  const std::string stats = images::stats();
  std::printf("stats: %s\n", stats.c_str());
  check(stats.find("aborted=1") != std::string::npos, "the released slow picture's transfer was abandoned");
  // Loaded again: from the disk cache the warm fetches and the loads filled.
  const auto again = images::load(base + "/img/33.png", 40, 30, images::Fit::cover, true, result, error);
  images::Result warmed;
  for (int i = 0; i < 100 && !warmed.ready && !warmed.failed; ++i) {
    for (auto& r : images::poll([](std::uint32_t) {})) if (r.id == again) warmed = r;
    std::this_thread::sleep_for(20ms);
  }
  check(warmed.ready && images::stats().find("disk=1") != std::string::npos, "a warmed picture loads from the disk cache");
  // A copy an earlier launch kept that does not decode: dropped, and the picture fetched again.
  const auto replanted = wait_for(images::load(planted, 40, 30, images::Fit::cover, true, result, error));
  check(replanted.ready && file_size(cache_file(cache, planted)) > planted_size,
        "a kept copy that does not decode is fetched again and replaced (" + (replanted.ready ? std::string("ready") : replanted.error) + ")");
  // The connection closes halfway and Sony's client calls the body whole: short of its Content-Length, it is tried again.
  const auto cut = wait_for(images::load(base + "/img/short/7.png?sony-short", 40, 30, images::Fit::cover, true, result, error));
  check(cut.ready, "a picture whose connection closed halfway is fetched again (" + (cut.ready ? std::string("ready") : cut.error) + ")");
  // An error page sent as a picture fails and is not kept on disk; asked for again, the page held in memory does not
  // decode either, so the picture is fetched again.
  const std::string paged = base + "/img/page/8.png";
  const auto page = wait_for(images::load(paged, 40, 30, images::Fit::cover, true, result, error));
  check(page.failed && page.error.find("not a decodable") != std::string::npos && file_size(cache_file(cache, paged)) < 0,
        "an error page sent as a picture fails and is not kept on disk (" + (page.failed ? page.error : std::string("ready")) + ")");
  const auto repaged = wait_for(images::load(paged, 50, 40, images::Fit::cover, true, result, error));
  check(repaged.ready && file_size(cache_file(cache, paged)) > 0,
        "asked for again, it is fetched again, shown and kept (" + (repaged.ready ? std::string("ready") : repaged.error) + ")");
  images::stop([](std::uint32_t) {});
  network::stop();
  std::printf("%d passed, %d failed\n", passes, failures);
  return failures ? 1 : 0;
}
