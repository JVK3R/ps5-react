// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// GoldHEN's lift (goldhen.hpp).
#include "goldhen.hpp"
#include "ps4_log.hpp"
#include <csignal>
#include <unistd.h>

extern "C" {
long ps4_goldhen_call(std::uint64_t command, void* data);
long ps4_syscall3(long number, long a, long b, long c);
}

// GoldHEN's own system call (500), as its plugin SDK makes it (github.com/GoldHEN/GoldHEN_Plugins_SDK, MIT): the
// command in the first argument, its data in the second. A refusal comes back as minus the error number. And any
// other three-argument system call, the same way.
__asm__(
    ".globl ps4_goldhen_call\n"
    "ps4_goldhen_call:\n"
    "  movq $500, %rax\n"
    "  movq %rcx, %r10\n"
    "  syscall\n"
    "  jb 1f\n"
    "  retq\n"
    "1:\n"
    "  negq %rax\n"
    "  retq\n"
    ".globl ps4_syscall3\n"
    "ps4_syscall3:\n"
    "  movq %rdi, %rax\n"
    "  movq %rsi, %rdi\n"
    "  movq %rdx, %rsi\n"
    "  movq %rcx, %rdx\n"
    "  syscall\n"
    "  jb 2f\n"
    "  retq\n"
    "2:\n"
    "  negq %rax\n"
    "  retq\n");

namespace goldhen {
namespace {
constexpr std::uint64_t kVersion = 0, kJailbreak = 2, kUnjailbreak = 3;
// Without GoldHEN the call number is unused, and the kernel answers an unused call with SIGSYS, which would end the
// app: it is ignored for the question, and the call then fails with ENOSYS. GoldHEN gives its SDK version the way the
// kernel gives an error (v2.4b18: 0x100 with the carry set, which the call above turns into -0x100), so any answer
// but ENOSYS is GoldHEN's.
constexpr long kNoSuchCall = 78;
std::mutex lifts;
} // namespace

bool present() {
  static const bool here = [] {
    const auto previous = std::signal(SIGSYS, SIG_IGN);
    const long answer = ps4_goldhen_call(kVersion, nullptr);
    std::signal(SIGSYS, previous);
    const bool found = answer != -kNoSuchCall;
    ps4_log::write("[PS4-REACT] GoldHEN SDK %s 0x%lx", found ? "answers, version" : "does not answer:", answer < 0 ? -answer : answer);
    return found;
  }();
  return here;
}

Lifted::Lifted() : lock_(lifts) {
  if (!present()) return;
  const long result = ps4_goldhen_call(kJailbreak, &backup_);
  lifted_ = result == 0;
  // The first lift and any refusal are logged; an install's progress reads lift twice a second.
  static bool logged = false;
  if (!lifted_ || !logged) ps4_log::write("[PS4-REACT] GoldHEN lift %ld (uid %u)", result, static_cast<unsigned>(getuid()));
  logged = true;
}

Lifted::~Lifted() {
  if (!lifted_) return;
  const long result = ps4_goldhen_call(kUnjailbreak, &backup_);
  if (result) ps4_log::write("[PS4-REACT] GoldHEN did not put the app back (%ld)", result);
}

int nmount(void* iov, unsigned count, std::uint64_t flags) {
  return static_cast<int>(ps4_syscall3(378, reinterpret_cast<long>(iov), count, static_cast<long>(flags)));
}
} // namespace goldhen
