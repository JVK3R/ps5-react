// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
// operator new on the PS4, as libc++'s (malloc, then the new-handler, then std::bad_alloc), with the size of a refused
// request in the log first. Beta 2's crashes were std::bad_alloc thrown while building short strings, with memory to
// spare: the size says whether the heap ran out or a string's length was garbage. libc++'s own operators are weak, so
// these replace them. Built with exceptions (tools/build_ps4.py), as image_loader.cpp is.
#include "ps4_log.hpp"
#include <cstdlib>
#include <new>

void* operator new(std::size_t size) {
  if (size == 0) size = 1;
  for (;;) {
    if (void* block = std::malloc(size)) return block;
    std::new_handler handler = std::get_new_handler();
    if (!handler) {
      ps4_log::write("[PS4-REACT] memory: a request for %zu bytes was refused", size);
      throw std::bad_alloc();
    }
    handler();
  }
}

void* operator new[](std::size_t size) { return ::operator new(size); }
