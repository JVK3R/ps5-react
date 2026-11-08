// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// The PS4's network.hpp on Sony's HTTP client (sce_http.hpp) in place of curl: the same tasks, states, snapshots and
// error messages as the PS5's shared/network.cpp, with simpler means. Worker threads take the queue a task each; a file
// download writes <destination>.part and resumes it from where it stopped (<destination>.resume holds what the server
// must still match), then is checked against its SHA-256 and moved into place. One connection on the PS4 moves a few
// hundred KB a second at best, so a large file from a server that answers ranges comes in 8 MiB pieces over several
// connections at once, as the PS5's curl does (run_parallel); any other comes over one.
#include "network.hpp"
#include "crc32.hpp"
#include "image_loader.hpp"
#include "ps4_log.hpp"
#include "sce_http.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iterator>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <random>
#include <sys/stat.h>
#include <unistd.h>

namespace network {
namespace {
using Clock = std::chrono::steady_clock;
// Two downloads at most, so requests (the catalog, the store's pages) always have a worker of their own.
constexpr unsigned kWorkers = 4, kMaxDownloads = 2, kMaxJobs = 8, kAttempts = 8;
// A download in pieces: the most connections it takes (the app asks for up to 64, as on the PS5; two downloads at
// eight each leave Sony's pools room for the pictures), how big a piece, and the smallest file worth it (the tests make
// them small, to download their few-MB file in pieces).
#ifndef PS4_REACT_PIECE
#define PS4_REACT_PIECE (8ull << 20)
#define PS4_REACT_PARALLEL_FROM (16ull << 20)
#endif
// PS4 Beta 3 tried sixteen: TorBox's CDN refused six of them at once (HTTP 429) and the other ten went at half the
// speed each, the same 11-13 MB/s in all, so eight it stays.
constexpr unsigned kConnections = 8;
// PS4 Beta 4: an Archive.org file takes more. One Archive.org connection moves about 0.6 MB/s on the PS4 (players'
// logs, November 2026), so eight left most lines idle, and Archive.org's servers turn away ranges past about a dozen
// connections each (what the PS5's curl window learned, which is how the PS5 fills a line from them). Twelve on one
// server, six a server over the file's own servers (the mirrors state/download-sources.js names), 24 at most.
constexpr unsigned kArchiveAlone = 12, kArchivePerServer = 6, kArchiveConnections = 24;
// PS4 Beta 3: each connection writes its bytes 2 MiB at a time. Written as they came (64 KiB from each of eight
// connections in turn), a file lay on the console's hard drive in interleaved slivers, and the console's installer,
// which reads it back in order, installed such packages at 6-15 MB/s where unpacked ones (written in order) went at
// 13-35 (players' logs, 2026-11-02). At 1 MiB, the same console installed a downloaded package at 18 MB/s, where it
// had taken one at 6 and an unpacked one at 23.
constexpr std::size_t kWriteChunk = 2 << 20;
constexpr std::uint64_t kPiece = PS4_REACT_PIECE, kParallelFrom = PS4_REACT_PARALLEL_FROM;

struct Job {
  Job(Request value, std::uint32_t id) : request(std::move(value)) {
    snapshot.id = id;
    snapshot.destination = request.destination;
    snapshot.binary = request.binary;
    snapshot.url = request.url;
  }
  bool file() const { return !request.destination.empty(); }
  Request request;
  std::mutex mutex; // the snapshot and client
  Snapshot snapshot;
  // The client running it, and those of its extra connections, so cancel() can end the requests they wait on.
  sce_http::Client* client = nullptr;
  std::vector<sce_http::Client*> helpers;
  std::atomic<bool> cancelled{false}, finalized{false};
};

std::mutex mutex; // the lists below
std::condition_variable wake;
std::vector<std::shared_ptr<Job>> jobs;
std::deque<std::shared_ptr<Job>> waiting;
std::uint32_t next_id = 1;
unsigned downloads = 0, worker_count = 0;
bool started = false, stopping = false;
std::string start_error;
pthread_t workers[kWorkers];
std::atomic<bool> downloading_file{false};
std::atomic<std::uint64_t> rate_limit{0};

// The shared budget of the rate limit: bytes downloads may still take now.
std::mutex rate_mutex;
double rate_budget = 0;
Clock::time_point rate_refilled = Clock::now();

void pace(std::size_t bytes, const Job& job) {
  const std::uint64_t limit = rate_limit.load();
  if (!limit || job.request.unlimited) return;
  double wait = 0;
  {
    std::lock_guard lock(rate_mutex);
    const auto now = Clock::now();
    const double elapsed = std::chrono::duration<double>(now - rate_refilled).count();
    rate_refilled = now;
    // A quarter of a second's worth can build up, so a pause does not end in a burst.
    rate_budget = std::min(rate_budget + elapsed * limit, limit / 4.0);
    rate_budget -= bytes;
    if (rate_budget < 0) wait = -rate_budget / limit;
  }
  if (wait > 0) usleep(static_cast<useconds_t>(std::min(wait, 2.0) * 1e6));
}

std::string system_error(const char* what) { return std::string(what) + ": " + std::strerror(errno); }

// The host a URL names, for the log: never its path or query, which can carry a provider's token.
std::string host_of(const std::string& url) {
  const std::size_t scheme = url.find("://");
  const std::size_t start = scheme == std::string::npos ? 0 : scheme + 3;
  std::string host = url.substr(start, url.find_first_of("/?#", start) - start);
  if (const std::size_t at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
  return host;
}

void finish(Job& job, const char* state) {
  std::lock_guard lock(job.mutex);
  job.snapshot.state = state;
  job.snapshot.connections = 0;
  job.snapshot.bytes_per_second = 0;
  job.finalized = true;
}

void fail(Job& job, const std::string& reason) {
  if (job.cancelled) return finish(job, "cancelled");
  platform_log(((job.file() ? "download failed: " : "request failed: ") + reason + "; host " + host_of(job.request.url)).c_str());
  {
    std::lock_guard lock(job.mutex);
    job.snapshot.error = reason;
  }
  finish(job, "failed");
}

void set_state(Job& job, const char* state) {
  std::lock_guard lock(job.mutex);
  job.snapshot.state = state;
}

bool congested(int status) { return status == 408 || status == 429 || (status >= 500 && status <= 599); }

bool archive_host(const std::string& url) {
  const std::string host = host_of(url);
  return host == "archive.org" || (host.size() > 12 && host.compare(host.size() - 12, 12, ".archive.org") == 0);
}

// The connections a download in pieces takes: Archive.org's by its servers, any other's kConnections.
unsigned connections_for(const Request& r) {
  if (!archive_host(r.url)) return std::min(r.connections, kConnections);
  const auto servers = static_cast<unsigned>(1 + r.mirrors.size());
  return std::min(r.connections, servers < 2 ? kArchiveAlone : std::min(kArchiveConnections, kArchivePerServer * servers));
}

unsigned retry_after(const sce_http::Exchange& x) {
  unsigned seconds = 0;
  const std::string& value = x.header("retry-after");
  std::from_chars(value.data(), value.data() + value.size(), seconds);
  return std::min(seconds, 60u);
}

// From half a second, doubling up to 30 s, with jitter; never sooner than the server's Retry-After. False when the
// task was cancelled during the wait.
bool wait_retry(Job& job, unsigned attempt, unsigned after_seconds) {
  static thread_local std::minstd_rand random(static_cast<unsigned>(Clock::now().time_since_epoch().count()));
  const unsigned base = std::min(30000u, 500u << std::min(attempt - 1, 6u));
  const unsigned delay = std::max(after_seconds * 1000u, base / 2 + static_cast<unsigned>(random() % (base / 2 + 1)));
  for (unsigned waited = 0; waited < delay; waited += 50) {
    if (job.cancelled) return false;
    usleep(50000);
  }
  return !job.cancelled;
}

// Only bounded transfer metadata crosses into JS, as on the PS5; never cookies or auth headers.
std::vector<std::pair<std::string, std::string>> visible_headers(const sce_http::Exchange& x) {
  static constexpr const char* kShown[] = {"content-type", "content-length", "content-disposition", "content-range",
                                           "location", "hx-redirect", "etag", "last-modified", "retry-after"};
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& [name, value] : x.response_headers)
    if (std::find_if(std::begin(kShown), std::end(kShown), [&](const char* shown) { return name == shown; }) != std::end(kShown) &&
        std::none_of(out.begin(), out.end(), [&](const auto& item) { return item.first == name; }))
      out.emplace_back(name, value);
  return out;
}

void log_failure(const Job& job, const sce_http::Exchange& x, unsigned attempt) {
  ps4_log::write("[PS4-REACT] %s attempt %u failed: %s; HTTP %d from %s", job.file() ? "download" : "request", attempt,
                 x.error.empty() ? "server busy" : x.error.c_str(), x.status, host_of(x.url).c_str());
}

void run_request(Job& job, sce_http::Client& client) {
  const Request& r = job.request;
  sce_http::Exchange x;
  x.url = r.url;
  x.method = r.method;
  if (!r.body.empty() || r.method == "POST") x.body = &r.body;
  x.headers = r.headers;
  // Redirects are followed only without headers of the app's own, which may carry credentials, as on the PS5.
  x.follow_redirects = r.follow_redirects && r.headers.empty();
  std::string response;
  bool overflow = false;
  for (unsigned attempt = 1;; ++attempt) {
    set_state(job, attempt == 1 ? "connecting" : "downloading");
    response.clear();
    overflow = false;
    const bool ok = client.perform(x, [&](const char* data, std::size_t size) {
      if (size > r.max_bytes - response.size()) {
        overflow = true;
        return false;
      }
      response.append(data, size);
      return true;
    }, &job.cancelled);
    if (job.cancelled) return finish(job, "cancelled");
    if (overflow) return fail(job, "response exceeds maxBytes");
    if (ok && !congested(x.status)) break;
    if (!ok && !x.transient) return fail(job, x.error);
    if (attempt >= kAttempts) return fail(job, ok ? "server answered HTTP " + std::to_string(x.status) : x.error);
    log_failure(job, x, attempt);
    {
      std::lock_guard lock(job.mutex);
      ++job.snapshot.retries;
    }
    if (!wait_retry(job, attempt, retry_after(x))) return finish(job, "cancelled");
  }
  // The run's first answer, in the log: the console reached the internet.
  static std::atomic<bool> answered{false};
  if (!answered.exchange(true)) ps4_log::write("[PS4-REACT] first answer: HTTP %d from %s", x.status, host_of(r.url).c_str());
  std::lock_guard lock(job.mutex);
  job.snapshot.status = x.status;
  job.snapshot.headers = visible_headers(x);
  job.snapshot.received = job.snapshot.total = response.size();
  job.snapshot.total_known = true;
  job.snapshot.body = std::move(response);
  job.snapshot.state = "completed";
  job.snapshot.connections = 0;
  job.finalized = true;
}

// <destination>.resume: what the bytes in <destination>.part were checked against. Its identity leaves the URL out
// (a re-resolved signed link still names the same file), as the PS5's checkpoint does.
// A download in pieces adds a fifth line: a '1' for each piece in hand, a '0' for each still to come.
struct Resume {
  std::string identity, validator;
  std::uint64_t total = 0;
  std::string pieces;
};

std::string identity_of(const Request& r) {
  return std::to_string(r.expected_bytes) + ":" + r.sha256 + (r.window ? "@" + std::to_string(r.remote_offset) : std::string());
}

bool read_resume(const std::string& path, Resume& out) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return false;
  char text[16384];
  const std::size_t size = std::fread(text, 1, sizeof text - 1, file);
  std::fclose(file);
  text[size] = '\0';
  char* lines[5] = {};
  char* cursor = text;
  for (char*& line : lines) {
    char* end = std::strchr(cursor, '\n');
    if (!end) break;
    *end = '\0';
    line = cursor;
    cursor = end + 1;
  }
  const bool pieces = lines[0] && std::strcmp(lines[0], "ps4-resume 2") == 0;
  if (!lines[3] || (!pieces && std::strcmp(lines[0], "ps4-resume 1") != 0) || (pieces && !lines[4])) return false;
  out.identity = lines[1];
  out.validator = lines[2];
  out.pieces = pieces ? lines[4] : "";
  return std::from_chars(lines[3], lines[3] + std::strlen(lines[3]), out.total).ec == std::errc{};
}

bool write_resume(const std::string& path, const Resume& resume) {
  const std::string temporary = path + ".tmp";
  std::FILE* file = std::fopen(temporary.c_str(), "wb");
  if (!file) return false;
  const bool ok = resume.pieces.empty()
                     ? std::fprintf(file, "ps4-resume 1\n%s\n%s\n%llu\n", resume.identity.c_str(), resume.validator.c_str(),
                                    static_cast<unsigned long long>(resume.total)) > 0
                     : std::fprintf(file, "ps4-resume 2\n%s\n%s\n%llu\n%s\n", resume.identity.c_str(), resume.validator.c_str(),
                                    static_cast<unsigned long long>(resume.total), resume.pieces.c_str()) > 0;
  return std::fclose(file) == 0 && ok && std::rename(temporary.c_str(), path.c_str()) == 0;
}

// "bytes first-last/total"
bool content_range(const std::string& value, std::uint64_t& first, std::uint64_t& total) {
  if (value.rfind("bytes ", 0) != 0) return false;
  const std::size_t dash = value.find('-'), slash = value.find('/');
  if (dash == std::string::npos || slash == std::string::npos || dash > slash) return false;
  return std::from_chars(value.data() + 6, value.data() + dash, first).ec == std::errc{} &&
         std::from_chars(value.data() + slash + 1, value.data() + value.size(), total).ec == std::errc{};
}

std::string file_digest(const std::string& path, const Job& job) {
  const int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) return {};
  Sha256 hash;
  std::vector<char> chunk(1024 * 1024);
  ssize_t count;
  while ((count = read(fd, chunk.data(), chunk.size())) > 0 && !job.cancelled) hash.update(chunk.data(), static_cast<std::size_t>(count));
  close(fd);
  return count == 0 ? hash.finish() : std::string();
}

// The CRC-32 of a file's bytes [from, from + size), read back (pieces an earlier session downloaded). False when the
// file could not be read.
bool crc_of(int fd, std::uint64_t from, std::uint64_t size, std::uint32_t& out, const Job& job) {
  std::vector<char> chunk(1024 * 1024);
  std::uint32_t crc = 0;
  while (size && !job.cancelled) {
    const ssize_t got = pread(fd, chunk.data(), static_cast<std::size_t>(std::min<std::uint64_t>(size, chunk.size())), static_cast<off_t>(from));
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) return false;
    crc = crc::update(crc, chunk.data(), static_cast<std::size_t>(got));
    from += static_cast<std::uint64_t>(got);
    size -= static_cast<std::uint64_t>(got);
  }
  out = crc;
  return !size;
}

// The file in place: synced, checked against its SHA-256 and its CRC-32 when given (`crc`: the CRC its bytes had as
// they came, or none when it must be read back), moved to its name.
void complete_file(Job& job, int& fd, const std::string& partial, const std::string& checkpoint, std::uint64_t total,
                   const std::uint32_t* crc = nullptr) {
  const Request& r = job.request;
  if (r.has_crc32) {
    std::uint32_t got = 0;
    if (crc) got = *crc;
    else {
      set_state(job, "verifying");
      if (!crc_of(fd, 0, total, got, job)) return job.cancelled ? finish(job, "cancelled") : fail(job, system_error("read the file to check it"));
    }
    if (got != r.crc32) {
      ps4_log::write("[PS4-REACT] download: CRC-32 %08x, %08x expected", got, r.crc32);
      close(fd);
      fd = -1;
      unlink(partial.c_str());
      unlink(checkpoint.c_str());
      return fail(job, "the file is damaged: its CRC-32 does not match (download it again)");
    }
  }
  if (fsync(fd) != 0) return fail(job, system_error("sync partial file"));
  close(fd);
  fd = -1;
  if (!r.sha256.empty()) {
    set_state(job, "verifying");
    const std::string digest = file_digest(partial, job);
    if (job.cancelled) return finish(job, "cancelled");
    if (digest.empty()) return fail(job, "SHA-256 verification failed");
    if (digest != r.sha256) {
      unlink(partial.c_str());
      unlink(checkpoint.c_str());
      return fail(job, "SHA-256 mismatch");
    }
  }
  if (std::rename(partial.c_str(), r.destination.c_str()) != 0) return fail(job, system_error("move completed file into place"));
  unlink(checkpoint.c_str());
  std::lock_guard lock(job.mutex);
  job.snapshot.received = job.snapshot.written = job.snapshot.total = total;
  job.snapshot.total_known = true;
  job.snapshot.bytes_per_second = 0;
  job.snapshot.connections = 0;
  job.snapshot.state = "completed";
  job.finalized = true;
}

// A download in pieces, shared by its connections. resume.pieces holds each piece's state: '1' in hand, '0' still to
// come, 'w' being fetched (saved as '0': a piece cut off comes again whole).
// A window of the server's file (Request::window) is fetched at `skip` on; `whole` is the server's own size.
// crcs holds each piece's CRC-32 as it came (crc_known '1'), when the request asks for one.
struct Pieces {
  Pieces(Job& job, int fd, std::vector<std::string> urls, std::string checkpoint, std::uint64_t total, std::uint64_t skip,
         std::uint64_t whole, Resume& resume)
      : job(job), fd(fd), urls(std::move(urls)), checkpoint(std::move(checkpoint)), total(total), skip(skip), whole(whole),
        resume(resume), crcs(resume.pieces.size()), crc_known(resume.pieces.size(), '0') {}
  Job& job;
  const int fd;
  // The file's servers: the one that answered the first range, then the request's other sources (its mirrors).
  const std::vector<std::string> urls;
  const std::string checkpoint;
  const std::uint64_t total, skip, whole;
  std::mutex mutex; // everything below, and resume
  Resume& resume;
  std::string error; // the first failure, which ends the download
  unsigned live = 0; // connections fetching a piece
  std::uint64_t received = 0;
  Clock::time_point window_start = Clock::now(), shown{};
  std::uint64_t window_bytes = 0;
  double speed = 0;
  std::vector<std::uint32_t> crcs;
  std::string crc_known;
};

bool save_pieces(Pieces& p) {
  Resume saved = p.resume;
  std::replace(saved.pieces.begin(), saved.pieces.end(), 'w', '0');
  return write_resume(p.checkpoint, saved);
}

// Counts `bytes` in (minus, for a piece that starts over) and shows the progress four times a second.
void show(Pieces& p, std::int64_t bytes) {
  std::lock_guard lock(p.mutex);
  const auto now = Clock::now();
  p.received += bytes;
  if (bytes > 0) p.window_bytes += static_cast<std::uint64_t>(bytes);
  const double seconds = std::chrono::duration<double>(now - p.window_start).count();
  if (seconds >= 1) {
    p.speed = p.window_bytes / seconds;
    p.window_bytes = 0;
    p.window_start = now;
  }
  if (bytes > 0 && now - p.shown < std::chrono::milliseconds(250)) return;
  p.shown = now;
  std::lock_guard job_lock(p.job.mutex);
  p.job.snapshot.received = p.job.snapshot.written = p.received;
  p.job.snapshot.total = p.total;
  p.job.snapshot.total_known = true;
  p.job.snapshot.bytes_per_second = p.speed;
  p.job.snapshot.connections = std::max(1u, p.live);
}

// One connection's work: the next piece still to come, until none is left or the download fails. With mirrors, each
// connection has a home server (`home`, counted over p.urls) for its pieces, and a piece that fails there is asked
// of the next server: one of a file's servers can fail between pieces while the others answer (0.1.2: Archive.org's
// own pick for a whole item answered HTTP 500 half the time, its other servers slowly but always).
void fetch_pieces(Pieces& p, sce_http::Client& client, unsigned home) {
  const Request& r = p.job.request;
  const std::size_t servers = p.urls.size();
  const unsigned attempts = kAttempts + 4 * static_cast<unsigned>(servers - 1);
  // The bytes come in here and go to the file kWriteChunk at a time, from `at - pending.size()` on.
  std::vector<char> pending;
  pending.reserve(kWriteChunk);
  for (;;) {
    std::size_t index;
    {
      std::lock_guard lock(p.mutex);
      if (!p.error.empty() || p.job.cancelled) return;
      if ((index = p.resume.pieces.find('0')) == std::string::npos) return;
      p.resume.pieces[index] = 'w';
      ++p.live;
    }
    const std::uint64_t first = index * kPiece, last = std::min(p.total, first + kPiece) - 1;
    std::uint64_t at = first;
    std::uint32_t crc = 0; // of [first, at)
    std::string failure;
    std::size_t server = home % servers;
    for (unsigned attempt = 1;; ++attempt) {
      sce_http::Exchange x;
      x.url = p.urls[server];
      x.headers = r.headers;
      x.follow_redirects = r.follow_redirects && r.headers.empty();
      x.headers.push_back("Range: bytes=" + std::to_string(p.skip + at) + "-" + std::to_string(p.skip + last));
      std::string refused;
      bool unwritten = false;
      pending.clear();
      const auto flush = [&] {
        for (std::size_t done = 0; done < pending.size();) {
          const ssize_t wrote = pwrite(p.fd, pending.data() + done, pending.size() - done,
                                       static_cast<off_t>(at - pending.size() + done));
          if (wrote < 0 && errno == EINTR) continue;
          if (wrote <= 0) {
            refused = system_error("write partial file");
            unwritten = true;
            return false;
          }
          done += static_cast<std::size_t>(wrote);
        }
        pending.clear();
        return true;
      };
      const auto head = [&] {
        std::uint64_t from = 0, whole = 0;
        if (x.status == 206 && content_range(x.header("content-range"), from, whole) && from == p.skip + at && whole == p.whole) return true;
        if (x.status == 401 || x.status == 403)
          refused = "provider denied the file; link expired or browser verification required (HTTP " + std::to_string(x.status) + ")";
        else if (x.status >= 200 && x.status <= 299)
          refused = "the server stopped sending the file in pieces";
        return false;
      };
      const bool ok = client.perform(x, [&](const char* data, std::size_t size) {
        // Never past the piece: a server that sends more is stopped there.
        const bool beyond = size > last + 1 - at;
        if (beyond) size = static_cast<std::size_t>(last + 1 - at);
        pending.insert(pending.end(), data, data + size);
        if (r.has_crc32) crc = crc::update(crc, data, size);
        at += size;
        if (pending.size() >= kWriteChunk && !flush()) return false;
        show(p, static_cast<std::int64_t>(size));
        pace(size, p.job);
        return !p.job.cancelled && !beyond;
      }, &p.job.cancelled, head);
      // What came before the request ended goes to the file before anything else is decided: a retry asks the
      // server from `at` on, and a piece is only counted in hand once all of it is written.
      if (!pending.empty() && !flush()) {
        failure = refused;
        break;
      }
      if (p.job.cancelled || at > last) break;
      // 0.1.3 (PS4 Beta 3): HTTP 429 asks for fewer connections at once (TorBox's CDN to a resumed download's eight:
      // every one was refused within 50 ms and a piece ran out of tries). This connection hands its piece back and
      // stops, unless it is the last one fetching, which waits and asks again as before. PS4 Beta 4: so does one
      // Sony's pools have no room for (an Archive.org download's many connections beside the pictures').
      const bool no_room = !ok && x.error.find("out of memory") != std::string::npos;
      if ((ok && x.status == 429) || no_room) {
        bool shed = false;
        {
          std::lock_guard lock(p.mutex);
          if (p.live > 1) {
            --p.live;
            p.resume.pieces[index] = '0';
            shed = true;
          }
        }
        if (shed) {
          if (at > first) show(p, -static_cast<std::int64_t>(at - first));
          ps4_log::write("[PS4-REACT] download: %s; one connection stops", no_room ? ("no room for another connection (" + x.error + ")").c_str()
                                                                                    : (host_of(x.url) + " asked for fewer connections (HTTP 429)").c_str());
          return;
        }
      }
      // A server that refuses the piece (no range, denied) is a failure when it is the only one; with mirrors the
      // next is asked. A write that failed is the drive's, whichever server sent the bytes.
      if (!refused.empty() && x.status && (unwritten || servers < 2 || attempt >= attempts)) {
        failure = refused;
        break;
      }
      const bool retry = !refused.empty() || (ok ? (congested(x.status) || (x.status >= 200 && x.status <= 299)) : x.transient);
      if (!retry || attempt >= attempts) {
        failure = ok ? "server answered HTTP " + std::to_string(x.status) : x.error;
        break;
      }
      log_failure(p.job, x, attempt);
      {
        std::lock_guard lock(p.job.mutex);
        ++p.job.snapshot.retries;
      }
      // The next server takes the next attempt, after a wait that grows with each round of them.
      server = (server + 1) % servers;
      const unsigned round = static_cast<unsigned>((attempt + servers - 1) / servers);
      if (!wait_retry(p.job, round, retry_after(x))) break;
    }
    // All of it came and all of it is written (a piece whose last bytes could not be written is not in hand).
    const bool whole = at > last && failure.empty();
    if (!whole) show(p, -static_cast<std::int64_t>(at - first));
    std::lock_guard lock(p.mutex);
    --p.live;
    if (!whole) {
      p.resume.pieces[index] = '0';
      if (p.error.empty()) p.error = failure;
      return;
    }
    p.resume.pieces[index] = '1';
    p.crcs[index] = crc;
    p.crc_known[index] = '1';
    if (!save_pieces(p) && p.error.empty()) p.error = system_error("save checkpoint");
  }
}

struct Helper {
  Pieces* pieces;
  unsigned home;
  pthread_t thread;
};

void* fetch_helper(void* value) {
  const Helper& helper = *static_cast<Helper*>(value);
  Pieces& p = *helper.pieces;
  sce_http::Client client;
  {
    std::lock_guard lock(p.job.mutex);
    p.job.helpers.push_back(&client);
  }
  fetch_pieces(p, client, helper.home);
  std::lock_guard lock(p.job.mutex);
  p.job.helpers.erase(std::find(p.job.helpers.begin(), p.job.helpers.end(), &client));
  return nullptr;
}

enum class Outcome { single, done, failed };

// The file in pieces over several connections, when the server answers a range and the file is large: a one-byte
// request first says both (and the address after any redirect). `single` leaves the file to one connection, untouched;
// `failed` has ended the task. A download saved over one connection keeps its whole pieces.
Outcome run_parallel(Job& job, sce_http::Client& client, int fd, Resume& resume, std::uint64_t part_size,
                     const std::string& checkpoint, std::uint64_t& total, std::uint32_t& crc_out) {
  const Request& r = job.request;
  const unsigned connections = connections_for(r);
  if (connections < 2) return Outcome::single;
  // The request's address, then its mirrors: the first that answers a range serves the probe.
  std::vector<std::string> sources{r.url};
  for (const std::string& mirror : r.mirrors)
    if (std::find(sources.begin(), sources.end(), mirror) == sources.end()) sources.push_back(mirror);
  const std::uint64_t skip = r.window ? r.remote_offset : 0;
  sce_http::Exchange x;
  bool ok = false;
  std::size_t answered = 0;
  for (; answered < sources.size(); ++answered) {
    x = sce_http::Exchange{};
    x.url = sources[answered];
    x.headers = r.headers;
    x.follow_redirects = r.follow_redirects && r.headers.empty();
    x.headers.push_back("Range: bytes=" + std::to_string(skip) + "-" + std::to_string(skip));
    // A server that sends more than the byte asked for is stopped soon after.
    std::size_t probed = 0;
    ok = client.perform(x, [&](const char*, std::size_t size) { return (probed += size) <= 64 * 1024; }, &job.cancelled);
    if (job.cancelled) {
      finish(job, "cancelled");
      return Outcome::failed;
    }
    if ((ok && x.status == 206) || answered + 1 == sources.size()) break;
    ps4_log::write("[PS4-REACT] download: %s answered no range (%s); asking the next server", host_of(sources[answered]).c_str(),
                   ok ? ("HTTP " + std::to_string(x.status)).c_str() : x.error.c_str());
  }
  std::uint64_t first = 0, server = 0;
  const std::string &type = x.header("content-type"), &encoding = x.header("content-encoding");
  const bool ranged = ok && x.status == 206 && content_range(x.header("content-range"), first, server) && first == skip;
  // A window must lie inside the server's file; one that does not is the wrong file, whichever connection asks.
  if (r.window && ranged && server < skip + r.expected_bytes) {
    fail(job, "the server's file is shorter than the archive says it is");
    return Outcome::failed;
  }
  const std::uint64_t whole = r.window ? r.expected_bytes : server;
  if (!ranged || whole < kParallelFrom || (!r.window && r.expected_bytes && whole != r.expected_bytes) ||
      (!encoding.empty() && encoding != "identity") ||
      (r.reject_html && (type.rfind("text/html", 0) == 0 || type.rfind("application/xhtml+xml", 0) == 0)))
    return Outcome::single;
  const std::string& etag = x.header("etag");
  const std::string validator = !etag.empty() && etag.rfind("W/", 0) != 0 ? etag : x.header("last-modified");
  const std::size_t count = static_cast<std::size_t>((whole + kPiece - 1) / kPiece);
  std::string held(count, '0');
  if (resume.total == whole && resume.validator == validator && resume.pieces.size() == count) {
    held = resume.pieces;
    std::replace(held.begin(), held.end(), 'w', '0');
    // PS4 test build 11: a piece past the .part's end is not in it, whatever the .resume says (a .part deleted under
    // the background service left a .resume claiming 295 pieces).
    for (std::size_t i = 0; i < count; ++i)
      if (held[i] == '1' && std::min(whole, (i + 1) * kPiece) > part_size) held[i] = '0';
  } else if (resume.total == whole && resume.validator == validator && resume.pieces.empty()) {
    for (std::size_t i = 0; i < count; ++i)
      if (std::min(whole, (i + 1) * kPiece) <= part_size) held[i] = '1';
  } else if (ftruncate(fd, 0) != 0) {
    fail(job, system_error("truncate partial file"));
    return Outcome::failed;
  }
  resume = Resume{identity_of(r), validator, whole, held};
  if (!write_resume(checkpoint, resume)) {
    fail(job, system_error("save checkpoint"));
    return Outcome::failed;
  }
  // The server that answered (after its redirect), then the others.
  std::vector<std::string> urls{x.url};
  for (std::size_t i = 0; i < sources.size(); ++i)
    if (i != answered) urls.push_back(sources[i]);
  Pieces p(job, fd, std::move(urls), checkpoint, whole, skip, server, resume);
  for (std::size_t i = 0; i < count; ++i)
    if (held[i] == '1') p.received += std::min(whole, (i + 1) * kPiece) - i * kPiece;
  set_state(job, "downloading");
  show(p, 0);
  const std::size_t remaining = static_cast<std::size_t>(std::count(held.begin(), held.end(), '0'));
  ps4_log::write("[PS4-REACT] download: %llu MiB in %zu pieces (%zu to come) from %s%s%s", static_cast<unsigned long long>(whole >> 20),
                 count, remaining, host_of(x.url).c_str(), p.urls.size() > 1 ? (" and " + std::to_string(p.urls.size() - 1) + " more").c_str() : "",
                 r.window ? ", a window of its file" : "");
  // This thread is a connection too, at home on the first server; the helpers take the others in turn.
  std::vector<Helper> helpers(std::min<std::size_t>(connections - 1, remaining ? remaining - 1 : 0), Helper{&p, 0, {}});
  for (std::size_t i = 0; i < helpers.size(); ++i) helpers[i].home = static_cast<unsigned>(i + 1);
  std::size_t started = 0;
  for (Helper& helper : helpers) {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    // TLS handshakes run on the connection's own stack.
    pthread_attr_setstacksize(&attributes, 512 * 1024);
    const bool made = pthread_create(&helper.thread, &attributes, fetch_helper, &helper) == 0;
    pthread_attr_destroy(&attributes);
    if (!made) break;
    ++started;
  }
  fetch_pieces(p, client, 0);
  for (std::size_t i = 0; i < started; ++i) pthread_join(helpers[i].thread, nullptr);
  show(p, 0);
  if (job.cancelled) {
    finish(job, "cancelled");
    return Outcome::failed;
  }
  if (!p.error.empty()) {
    fail(job, p.error);
    return Outcome::failed;
  }
  if (resume.pieces.find_first_not_of('1') != std::string::npos) {
    fail(job, "the download stopped before its end");
    return Outcome::failed;
  }
  total = whole;
  // The whole file's CRC-32 from its pieces'; a piece an earlier session downloaded is read back for its own.
  if (r.has_crc32) {
    std::uint32_t crc = 0;
    for (std::size_t i = 0; i < count; ++i) {
      const std::uint64_t from = i * kPiece, size = std::min(whole, from + kPiece) - from;
      std::uint32_t piece = p.crcs[i];
      if (p.crc_known[i] != '1' && !crc_of(fd, from, size, piece, job)) {
        if (job.cancelled) finish(job, "cancelled");
        else fail(job, system_error("read the file to check it"));
        return Outcome::failed;
      }
      crc = crc::combine(crc, piece, size);
    }
    crc_out = crc;
  }
  return Outcome::done;
}

void run_download(Job& job, sce_http::Client& client) {
  const Request& r = job.request;
  set_state(job, "connecting");
  if (!r.pieces.empty()) return fail(job, "downloads in pieces (manifests) are not supported on the PS4 yet");
  struct stat existing{};
  if (lstat(r.destination.c_str(), &existing) == 0) {
    // A download that finished before the app last closed: reported again instead of fetched.
    if (r.recover_completed && S_ISREG(existing.st_mode) && existing.st_size > 0 &&
        (!r.expected_bytes || static_cast<std::uint64_t>(existing.st_size) == r.expected_bytes)) {
      std::lock_guard lock(job.mutex);
      job.snapshot.received = job.snapshot.written = job.snapshot.total = static_cast<std::uint64_t>(existing.st_size);
      job.snapshot.total_known = true;
      job.snapshot.state = "completed";
      job.finalized = true;
      return;
    }
    return fail(job, "destination already exists or cannot be inspected; choose a new destination");
  }
  if (errno != ENOENT) return fail(job, "destination already exists or cannot be inspected; choose a new destination");
  const std::string partial = r.destination + ".part", checkpoint = r.destination + ".resume";
  Resume resume;
  std::uint64_t offset = 0;
  struct stat part{};
  const bool saved = r.resume && lstat(partial.c_str(), &part) == 0 && S_ISREG(part.st_mode) && read_resume(checkpoint, resume) &&
                     resume.identity == identity_of(r) && static_cast<std::uint64_t>(part.st_size) <= resume.total;
  if (!saved) resume = Resume{identity_of(r), {}, 0, {}};
  // Read too: a CRC-32 check reads back what an earlier session wrote.
  // Open to every app (0666, whatever the umask): the background service (JoRAR, another app) takes a download over
  // from where this one stopped, and Beta 4's 0644 refused it (errno 13 on most players' consoles).
  const int fd = open(partial.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW, 0666);
  if (fd < 0) return fail(job, system_error("open partial file (parent must exist)"));
  fchmod(fd, 0666);
  struct Closer { int fd; ~Closer() { if (fd >= 0) close(fd); } } closer{fd};
  std::uint64_t parallel_total = 0;
  std::uint32_t parallel_crc = 0;
  switch (run_parallel(job, client, fd, resume, saved ? static_cast<std::uint64_t>(part.st_size) : 0, checkpoint, parallel_total, parallel_crc)) {
    case Outcome::failed: return;
    case Outcome::done: return complete_file(job, closer.fd, partial, checkpoint, parallel_total, r.has_crc32 ? &parallel_crc : nullptr);
    case Outcome::single: break;
  }
  // One connection: a download saved over one goes on from where its bytes end; one saved in pieces starts over.
  if (saved && resume.pieces.empty()) offset = static_cast<std::uint64_t>(part.st_size);
  else resume = Resume{identity_of(r), {}, 0, {}};
  if (!offset && ftruncate(fd, 0) != 0) return fail(job, system_error("truncate partial file"));
  // The CRC-32 of what is written so far (the bytes an earlier session saved, read back once).
  std::uint32_t crc = 0;
  if (r.has_crc32 && offset && !crc_of(fd, 0, offset, crc, job)) return fail(job, system_error("read the partial file"));
  const std::uint64_t skip = r.window ? r.remote_offset : 0;

  std::vector<std::string> sources{r.url};
  sources.insert(sources.end(), r.mirrors.begin(), r.mirrors.end());
  unsigned source = 0;
  std::uint64_t total = resume.total;
  bool total_known = total > 0;
  // Speed over the last second, for the snapshot.
  auto window_start = Clock::now();
  std::uint64_t window_bytes = 0;
  double speed = 0;
  auto publish = [&](bool force) {
    const auto now = Clock::now();
    const double seconds = std::chrono::duration<double>(now - window_start).count();
    if (!force && seconds < 0.25) return;
    if (seconds >= 1) {
      speed = window_bytes / seconds;
      window_bytes = 0;
      window_start = now;
    }
    std::lock_guard lock(job.mutex);
    job.snapshot.received = job.snapshot.written = offset;
    job.snapshot.total = total;
    job.snapshot.total_known = total_known;
    job.snapshot.bytes_per_second = speed;
    job.snapshot.connections = 1;
  };
  for (unsigned attempt = 1;; ++attempt) {
    sce_http::Exchange x;
    x.url = sources[source];
    x.headers = r.headers;
    x.follow_redirects = r.follow_redirects && r.headers.empty();
    if (r.window) {
      // A window asks for its own bytes only, from where they stopped.
      x.headers.push_back("Range: bytes=" + std::to_string(skip + offset) + "-" + std::to_string(skip + r.expected_bytes - 1));
      if (offset && !resume.validator.empty()) x.headers.push_back("If-Range: " + resume.validator);
    } else if (offset) {
      x.headers.push_back("Range: bytes=" + std::to_string(offset) + "-");
      if (!resume.validator.empty()) x.headers.push_back("If-Range: " + resume.validator);
    }
    if (lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0) return fail(job, system_error("seek partial file"));
    std::string refused;  // why the answer can't be the file (fails at once)
    bool write_failed = false;
    const auto head = [&] {
      if (x.status == 401 || x.status == 403) {
        refused = "provider denied the file; link expired or browser verification required (HTTP " + std::to_string(x.status) + ")";
        return false;
      }
      if (x.status < 200 || x.status > 299) return false; // judged after: busy servers retry, the rest fail
      const std::string& encoding = x.header("content-encoding");
      if (!encoding.empty() && encoding != "identity") {
        refused = "server sent the file with Content-Encoding " + encoding;
        return false;
      }
      const std::string& type = x.header("content-type");
      if (r.reject_html && (type.rfind("text/html", 0) == 0 || type.rfind("application/xhtml+xml", 0) == 0)) {
        refused = "provider returned a web page; browser verification required";
        return false;
      }
      std::uint64_t first = 0, whole = 0;
      if (r.window) {
        // Only the bytes asked for will do: a server that sends the whole file can't give a window of it.
        if (x.status != 206 || !content_range(x.header("content-range"), first, whole) || first != skip + offset) {
          refused = "the server does not send part of a file, which this download needs (HTTP " + std::to_string(x.status) + ")";
          return false;
        }
        if (whole < skip + r.expected_bytes) {
          refused = "the server's file is shorter than the archive says it is";
          return false;
        }
        total = r.expected_bytes;
        total_known = true;
      } else if (x.status == 206 && content_range(x.header("content-range"), first, whole) && first == offset) {
        total = whole;
        total_known = true;
      } else if (x.status == 200 || x.status == 206) {
        // The server sent the whole file (it ignored the range, or the file changed): start over.
        if (offset && (ftruncate(fd, 0) != 0 || lseek(fd, 0, SEEK_SET) < 0)) {
          refused = system_error("restart partial file");
          return false;
        }
        offset = 0;
        crc = 0;
        total = x.length_known ? x.content_length : 0;
        total_known = x.length_known;
      } else {
        refused = "server returned no file (HTTP " + std::to_string(x.status) + ")";
        return false;
      }
      if (r.expected_bytes && total_known && total != r.expected_bytes) {
        refused = "expectedBytes does not match the server file size";
        return false;
      }
      // A strong ETag, else Last-Modified, is what a later resume must match.
      const std::string& etag = x.header("etag");
      resume.validator = !etag.empty() && etag.rfind("W/", 0) != 0 ? etag : x.header("last-modified");
      resume.total = total;
      if (!write_resume(checkpoint, resume)) {
        refused = system_error("save checkpoint");
        return false;
      }
      set_state(job, "downloading");
      return true;
    };
    const bool ok = client.perform(x, [&](const char* data, std::size_t size) {
      for (std::size_t done = 0; done < size;) {
        const ssize_t wrote = write(fd, data + done, size - done);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) {
          write_failed = true;
          refused = system_error("write partial file");
          return false;
        }
        done += static_cast<std::size_t>(wrote);
      }
      if (r.has_crc32) crc = crc::update(crc, data, size);
      offset += size;
      window_bytes += size;
      publish(false);
      pace(size, job);
      return !job.cancelled;
    }, &job.cancelled, head);
    publish(true);
    if (job.cancelled) return finish(job, "cancelled");
    if (!refused.empty() && (write_failed || x.status != 0)) return fail(job, refused);
    const bool complete = ok && !x.stopped && x.status >= 200 && x.status <= 299 && (!total_known || offset == total);
    if (complete) break;
    // Failures worth another attempt: the connection (dropped mid-file, timed out, refused) and busy servers.
    const bool retry = ok ? (congested(x.status) || (x.status >= 200 && x.status <= 299)) : x.transient;
    if (!retry) return fail(job, ok ? "server answered HTTP " + std::to_string(x.status) : x.error);
    if (attempt >= kAttempts) return fail(job, ok ? "server answered HTTP " + std::to_string(x.status) : x.error);
    log_failure(job, x, attempt);
    {
      std::lock_guard lock(job.mutex);
      ++job.snapshot.retries;
    }
    // A mirror takes the next attempt; a lost source costs only speed.
    source = (source + 1) % sources.size();
    if (!wait_retry(job, attempt, retry_after(x))) return finish(job, "cancelled");
  }
  complete_file(job, closer.fd, partial, checkpoint, total_known ? total : offset, r.has_crc32 ? &crc : nullptr);
}

// The next task a worker may take: any request, or a download while fewer than kMaxDownloads run.
std::deque<std::shared_ptr<Job>>::iterator runnable() {
  return std::find_if(waiting.begin(), waiting.end(), [](const auto& job) { return !job->file() || downloads < kMaxDownloads; });
}

void* worker(void*) {
  sce_http::Client client;
  for (;;) {
    std::shared_ptr<Job> job;
    {
      std::unique_lock lock(mutex);
      wake.wait(lock, [] { return stopping || runnable() != waiting.end(); });
      if (stopping) break;
      const auto next = runnable();
      job = *next;
      waiting.erase(next);
      if (job->file()) {
        ++downloads;
        downloading_file = true;
      }
    }
    {
      std::lock_guard lock(job->mutex);
      job->client = &client;
    }
    if (job->cancelled) finish(*job, "cancelled");
    else if (job->file()) run_download(*job, client);
    else run_request(*job, client);
    {
      std::lock_guard lock(job->mutex);
      job->client = nullptr;
    }
    {
      std::lock_guard lock(mutex);
      if (job->file() && !--downloads) downloading_file = false;
    }
    wake.notify_all();
  }
  return nullptr;
}
} // namespace

bool start() {
  std::lock_guard lock(mutex);
  if (started) return true;
  if (!sce_http::start(start_error)) return false;
  stopping = false;
  for (worker_count = 0; worker_count < kWorkers; ++worker_count) {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    // TLS handshakes run on the worker's own stack.
    pthread_attr_setstacksize(&attributes, 512 * 1024);
    const bool made = pthread_create(&workers[worker_count], &attributes, worker, nullptr) == 0;
    pthread_attr_destroy(&attributes);
    if (!made) break;
  }
  if (!worker_count) {
    start_error = "network worker creation failed";
    return false;
  }
  started = true;
  return true;
}

void stop() {
  {
    std::lock_guard lock(mutex);
    if (!started) return;
    stopping = true;
    for (const auto& job : jobs) {
      job->cancelled = true;
      std::lock_guard job_lock(job->mutex);
      if (job->client) sce_http::abort(job->client->current.load());
      for (sce_http::Client* helper : job->helpers) sce_http::abort(helper->current.load());
    }
  }
  wake.notify_all();
  for (unsigned i = 0; i < worker_count; ++i) pthread_join(workers[i], nullptr);
  std::lock_guard lock(mutex);
  worker_count = 0;
  jobs.clear();
  waiting.clear();
  started = false;
  sce_http::stop();
}

std::uint32_t enqueue(Request request, std::string& error) {
  std::lock_guard lock(mutex);
  if (!started) {
    error = start_error.empty() ? "networking is not initialized" : start_error;
    return 0;
  }
  if (jobs.size() >= kMaxJobs) {
    error = "download/request queue is full (8 tasks); poll completed tasks";
    return 0;
  }
  for (const auto& job : jobs)
    if (!request.destination.empty() && job->request.destination == request.destination) {
      error = "destination already belongs to a queued task";
      return 0;
    }
  auto job = std::make_shared<Job>(std::move(request), next_id++);
  jobs.push_back(job);
  waiting.push_back(job);
  wake.notify_all();
  return job->snapshot.id;
}

void cancel(std::uint32_t id) {
  std::lock_guard lock(mutex);
  for (auto it = jobs.begin(); it != jobs.end(); ++it) {
    Job& job = **it;
    if (job.snapshot.id != id) continue;
    job.cancelled = true;
    const auto queued = std::find(waiting.begin(), waiting.end(), *it);
    if (queued != waiting.end()) {
      waiting.erase(queued);
      finish(job, "cancelled");
      return;
    }
    std::lock_guard job_lock(job.mutex);
    if (job.client) sce_http::abort(job.client->current.load());
    for (sce_http::Client* helper : job.helpers) sce_http::abort(helper->current.load());
    return;
  }
}

std::vector<Snapshot> poll() {
  std::vector<Snapshot> out;
  std::lock_guard lock(mutex);
  for (auto it = jobs.begin(); it != jobs.end();) {
    const auto& job = *it;
    {
      std::lock_guard job_lock(job->mutex);
      out.push_back(job->snapshot);
    }
    if (job->finalized) it = jobs.erase(it);
    else ++it;
  }
  return out;
}

void set_rate_limit(std::uint64_t bytes_per_second) { rate_limit = bytes_per_second; }
bool downloading() { return downloading_file; }
bool running() {
  std::lock_guard lock(mutex);
  return started;
}
const char* version() { return "libSceHttp (PS4)"; }

// curl's transport policy: the PS4 sends nothing through curl.
bool configure_transport(void*, const std::string&, bool) { return false; }
bool platform_start(std::string&) { return true; }
void platform_stop() {}
const char* ca_path() { return nullptr; }

void platform_log(const char* line) {
  const images::Memory image = images::memory();
  ps4_log::write("[PS4-REACT] %s img=%zu+%zuMiB", line, image.encoded >> 20, image.decoded >> 20);
}
} // namespace network
