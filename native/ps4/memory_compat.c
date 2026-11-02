/* Copyright (C) 2026 half144 and PS5 React contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Additional attribution term: see LICENSE-ATTRIBUTION.
 * Memory on the PS4, where the toolchain's musl and the console disagree (tools/build_ps4.py wraps the calls).
 * - realloc. The toolchain's musl shrinks a large block (one with its own mapping) with mremap, and when that fails
 *   it falls back to a new block and a copy, which copies the OLD size. On Linux mremap never fails there, so the copy
 *   never runs; the console has no mremap (the libc answers ENOSYS), so every such shrink wrote past the end of the
 *   smaller block. The app died of it now and then, the first minute of browsing or as an install finished: memcpy
 *   at the end of a fresh mapping as JSON.stringify trimmed its string (5.6 MB into 4.5 MB, "crash maps" showed it),
 *   and the overflow that landed inside the heap corrupted it quietly. A shrink is done here instead: a small one
 *   keeps the block, a large one copies the new size into a new block. Growing goes on to musl, whose copy is right.
 * - mmap and munmap pass through, and the last of them are kept for crash_log.c, which prints them with a fault
 *   ("crash maps"): what showed the realloc bug. */
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

struct ps4_mapping { uint64_t address, length, result; char op; };
enum { kMappings = 48 };
struct ps4_mapping ps4_mappings[kMappings];
uint64_t ps4_mapping_count;

static void note(char op, void* address, size_t length, uint64_t result) {
  const uint64_t at = __atomic_fetch_add(&ps4_mapping_count, 1, __ATOMIC_RELAXED) % kMappings;
  ps4_mappings[at] = (struct ps4_mapping){(uint64_t)(uintptr_t)address, length, result, op};
}

void* __real_mmap(void* address, size_t length, int protection, int flags, int fd, off_t offset);
int __real_munmap(void* address, size_t length);

void* __wrap_mmap(void* address, size_t length, int protection, int flags, int fd, off_t offset) {
  void* mapped = __real_mmap(address, length, protection, flags, fd, offset);
  note('m', address, length, (uint64_t)(uintptr_t)mapped);
  return mapped;
}

int __wrap_munmap(void* address, size_t length) {
  const int result = __real_munmap(address, length);
  note('u', address, length, (uint64_t)(int64_t)result);
  return result;
}

void* __real_realloc(void* block, size_t size);

/* Below this much spare room a shrink keeps the block as it is. */
enum { kKeepSpare = 64 * 1024 };

void* __wrap_realloc(void* block, size_t size) {
  if (!block || !size) return __real_realloc(block, size);
  const size_t usable = malloc_usable_size(block);
  if (size > usable) return __real_realloc(block, size);
  if (usable - size < kKeepSpare) return block;
  void* smaller = malloc(size);
  if (!smaller) return block;
  memcpy(smaller, block, size);
  free(block);
  return smaller;
}
