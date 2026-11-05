// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
// PKG installation through the console's app-install service, one package at a time.
namespace packages {
// `status`: the console's install stage ("transferring", "promoting", "playable").
struct Snapshot { std::uint32_t id = 0; std::string state = "queued", error, content_id, status; std::uint64_t written = 0, total = 0; };
std::uint32_t install(std::string path, std::string name, std::string& error);
// Stops reporting; an install the console already accepted carries on.
void cancel(std::uint32_t id);
std::vector<Snapshot> poll();
void stop();
#if defined(ORBIS)
// PS4: whether each title (CUSA00000) is on the console; `known` false when the console won't say.
std::vector<bool> installed(const std::vector<std::string>& titles, bool& known, bool games_only = false);
// PS4 Beta 4: a package at a web address, downloaded and installed by the console itself (package_installer.cpp).
int fetch(const std::string& url, const std::string& name, const std::string& content_id, const std::string& type,
          std::uint64_t size, std::string& error);
bool progress(int task, std::uint64_t& transferred, std::uint64_t& length, int& error);
// PS4 Beta 4: Jobee'sLair's own package, handed to the background service to install once the app has closed
// (package_installer.cpp). "" when it took it, else why not.
// PS4 test build 9: a request to the background service's downloads (/v1/fetch...): its HTTP status (0 when the
// service doesn't answer) and its JSON answer in `reply`.
int service_request(const std::string& method, const std::string& path, const std::string& body, std::string& reply);
std::string update_self(const std::string& path, const std::string& name, bool relaunch, const std::string& done_text,
                        const std::string& failed_text);
#endif
}
