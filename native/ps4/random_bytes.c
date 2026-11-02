/* Copyright (C) 2026 half144 and PS5 React contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Additional attribution term: see LICENSE-ATTRIBUTION.
 * Random bytes on the PS4, for the local server's session tokens (shared/http_server.cpp random_token): the PS4
 * build has no OpenSSL. From the console's generator, libSceRandom, at most 64 bytes a call. It is a system module
 * the app loads itself, and a function of a module that did not load is never called (its stub is unbound: the
 * call would jump nowhere). When it does not load, the kernel's kern.arandom. 0 when `size` bytes were written,
 * -1 when neither gave them. */
#include <stddef.h>
#include <stdint.h>
#include <sys/sysctl.h>

int32_t sceSysmoduleLoadModule(uint32_t id);
int sceRandomGetRandomNumber(void* buffer, size_t size);

enum { kRandomModule = 0x00BA, kMaxCall = 64, kMaxSysctl = 256 };

// 0 not tried yet, 1 loaded, -1 refused. Two threads loading it at once both get 0 back: loading is idempotent.
static volatile int loaded;

int ps4_random_bytes(void* buffer, size_t size) {
  if (!loaded) loaded = sceSysmoduleLoadModule(kRandomModule) == 0 ? 1 : -1;
  unsigned char* at = buffer;
  if (loaded == 1) {
    while (size) {
      const size_t chunk = size > kMaxCall ? kMaxCall : size;
      if (sceRandomGetRandomNumber(at, chunk) != 0) return -1;
      at += chunk;
      size -= chunk;
    }
    return 0;
  }
  int name[2] = {CTL_KERN, KERN_ARND};
  while (size) {
    size_t got = size > kMaxSysctl ? kMaxSysctl : size;
    if (sysctl(name, 2, at, &got, NULL, 0) != 0 || got == 0) return -1;
    at += got;
    size -= got;
  }
  return 0;
}
