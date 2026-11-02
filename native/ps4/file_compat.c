/* Copyright (C) 2026 half144 and PS5 React contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Additional attribution term: see LICENSE-ATTRIBUTION.
 * Files on the PS4, where the toolchain's musl and the console disagree (tools/build_ps4.py wraps the calls):
 * - The console's stat calls fill FreeBSD's struct stat (120 bytes, as Sony's SDK and shadPS4's OrbisKernelStat
 *   have it), while the toolchain's headers declare their own (128 bytes, other type sizes): a size read from it was
 *   the block count, so the picture cache read its files back cut short after a relaunch, and a download's partial
 *   file looked a few KB long. stat and fstat take the console's answer and hand on the toolchain's.
 * - musl makes lstat of fstatat, which it leaves unimplemented (ENOSYS, "Function not implemented"): every removal
 *   failed, and every download stopped before its first byte. The console refuses an app lstat itself (EPERM, as it
 *   does statfs: Sony's SDK offers games neither), so lstat answers as stat does. The drives an app writes to hold no
 *   links it could have made, and an app cannot make one there.
 * Which layout the console fills is checked once, on /app0/eboot.bin, whose size lseek gives; should it be the
 * toolchain's after all, the answers are handed on as they come (native_host.cpp logs which). */
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct freebsd_stat {
  uint32_t st_dev, st_ino;
  uint16_t st_mode, st_nlink;
  uint32_t st_uid, st_gid, st_rdev;
  struct timespec st_atim, st_mtim, st_ctim;
  int64_t st_size, st_blocks;
  uint32_t st_blksize, st_flags, st_gen;
  int32_t st_lspare;
  struct timespec st_birthtim;
};
_Static_assert(sizeof(struct freebsd_stat) == 120, "FreeBSD's struct stat, as the PS4's kernel fills it");

/* Room for either layout. */
union answer {
  struct stat musl;
  struct freebsd_stat console;
};

int __real_stat(const char* path, struct stat* st);
int __real_fstat(int fd, struct stat* st);

/* 1 when the console fills the toolchain's layout itself, 0 for FreeBSD's. */
static int toolchain_layout;

__attribute__((constructor)) static void check_layout(void) {
  const int fd = open("/app0/eboot.bin", O_RDONLY);
  if (fd < 0) return;
  union answer raw;
  memset(&raw, 0, sizeof raw);
  const off_t size = lseek(fd, 0, SEEK_END);
  if (size > 0 && __real_fstat(fd, &raw.musl) == 0) toolchain_layout = raw.musl.st_size == size && raw.console.st_size != size;
  close(fd);
}

int ps4_stat_layout_is_toolchains(void) { return toolchain_layout; }

static int hand_on(const union answer* raw, struct stat* st) {
  if (toolchain_layout) {
    *st = raw->musl;
    return 0;
  }
  const struct freebsd_stat* in = &raw->console;
  memset(st, 0, sizeof *st);
  st->st_dev = in->st_dev;
  st->st_ino = in->st_ino;
  st->st_mode = in->st_mode;
  st->st_nlink = in->st_nlink;
  st->st_uid = in->st_uid;
  st->st_gid = in->st_gid;
  st->st_rdev = in->st_rdev;
  st->st_atim = in->st_atim;
  st->st_mtim = in->st_mtim;
  st->st_ctim = in->st_ctim;
  st->st_size = in->st_size;
  st->st_blocks = in->st_blocks;
  st->st_blksize = in->st_blksize;
  st->st_flags = in->st_flags;
  st->st_gen = in->st_gen;
  st->st_birthtim = in->st_birthtim;
  return 0;
}

int __wrap_stat(const char* restrict path, struct stat* restrict st) {
  union answer raw;
  return __real_stat(path, &raw.musl) == 0 ? hand_on(&raw, st) : -1;
}

int __wrap_fstat(int fd, struct stat* st) {
  union answer raw;
  return __real_fstat(fd, &raw.musl) == 0 ? hand_on(&raw, st) : -1;
}

int __wrap_lstat(const char* restrict path, struct stat* restrict st) { return __wrap_stat(path, st); }
