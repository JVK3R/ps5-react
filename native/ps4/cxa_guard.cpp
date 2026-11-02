// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// The PS4's guard for function-local statics (__cxa_guard_acquire, _release and _abort), linked in place of
// libc++abi's (tools/build_ps4.py lists this file, so the archive's cxa_guard.o is never pulled in).
//
// libc++abi tells threads apart with syscall(SYS_gettid), which the toolchain's libc answers with -1 (ENOSYS): every
// thread had the same ID. So a thread that met a static another thread was still setting up took it for its own
// recursive initialization and aborted ("__cxa_guard_acquire detected recursive initialization"). 0.1.0 Beta 1 died
// so about 8 s after launch, when the cover loader's HTTP threads first read a response header at once
// (sce_http::Exchange::header's empty string). Here such a thread waits for the other to finish.
//
// The guard's first byte is "done", as the compiler's inline check reads it; its second, "being set up".
#include <cstdint>
#include <unistd.h>

namespace {
std::uint8_t* bytes(std::uint64_t* guard) { return reinterpret_cast<std::uint8_t*>(guard); }
} // namespace

extern "C" int __cxa_guard_acquire(std::uint64_t* guard) {
  std::uint8_t* g = bytes(guard);
  for (;;) {
    if (__atomic_load_n(&g[0], __ATOMIC_ACQUIRE)) return 0;
    std::uint8_t idle = 0;
    if (__atomic_compare_exchange_n(&g[1], &idle, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      if (!__atomic_load_n(&g[0], __ATOMIC_ACQUIRE)) return 1;
      __atomic_store_n(&g[1], 0, __ATOMIC_RELEASE);
      return 0;
    }
    usleep(50);
  }
}

extern "C" void __cxa_guard_release(std::uint64_t* guard) {
  std::uint8_t* g = bytes(guard);
  __atomic_store_n(&g[0], 1, __ATOMIC_RELEASE);
  __atomic_store_n(&g[1], 0, __ATOMIC_RELEASE);
}

extern "C" void __cxa_guard_abort(std::uint64_t* guard) { __atomic_store_n(&bytes(guard)[1], 0, __ATOMIC_RELEASE); }
