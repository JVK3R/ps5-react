// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// The PS4's background service (service_host.cpp): started once the app runs, stopped waiting for as it closes.
#pragma once
#include <string>

namespace service {
void start();
void stop();
// One request to the service on 127.0.0.1:9095 (a JSON `request_body` when not empty): its HTTP status, 0 when
// nothing answers, and its body in `body`.
int loopback(const char* method, const char* path, std::string& body, const std::string& request_body = {});
} // namespace service
