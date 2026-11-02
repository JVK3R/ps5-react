// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// GoldHEN's lift (its SDK's jailbreak command): root, the system's capabilities, out of the app's sandbox, for as long
// as a Lifted lives. The console's installer (package_installer.cpp) and the system folder the background service goes
// in (service_host.cpp) serve only a lifted app. Out of the sandbox the app no longer sees its own files (/app0, nor
// /download0), so a lift is kept to the few calls that need it; it is process-wide, and one at a time.
#pragma once
#include <cstdint>
#include <mutex>

namespace goldhen {
// Whether GoldHEN answers its SDK's call (asked once, logged).
bool present();

class Lifted {
 public:
  Lifted();
  ~Lifted();
  Lifted(const Lifted&) = delete;
  Lifted& operator=(const Lifted&) = delete;
  // Whether GoldHEN lifted the app: the calls that need it fail without.
  bool lifted() const { return lifted_; }

 private:
  struct Backup {
    std::uint32_t cr_uid, cr_ruid, cr_rgid, cr_groups;
    std::uint64_t cr_paid, cr_caps[2];
    void *cr_prison, *fd_cdir, *fd_jdir, *fd_rdir;
  };
  std::unique_lock<std::mutex> lock_;
  Backup backup_{};
  bool lifted_ = false;
};

// FreeBSD's nmount (378), which the toolchain's libc does not offer: the system folder's remount.
int nmount(void* iov, unsigned count, std::uint64_t flags);
} // namespace goldhen
