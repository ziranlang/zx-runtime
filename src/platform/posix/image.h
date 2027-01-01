#ifndef ZIRAN_POSIX_IMAGE_H
#define ZIRAN_POSIX_IMAGE_H

#include "zx/runtime.h"
#include "zx/image.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static inline size_t zx_posix_image_size(int fd, const char *path) {
  struct stat status;
  if (fd < 0 || fstat(fd, &status) || !S_ISREG(status.st_mode) || status.st_size <= 0 ||
      (uintmax_t)status.st_size > SIZE_MAX) {
    zx_error("cannot read %s", path);
  }
  return (size_t)status.st_size;
}

static inline void *zx_posix_map_sized(int fd, const char *path, size_t length) {
  void *bytes = mmap(NULL, length, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (bytes == MAP_FAILED) {
    zx_error("cannot map %s", path);
  }
  return bytes;
}

/* Consumes fd. The caller owns the mapping until it finishes reading the image. */
static inline void *zx_posix_map_file(int fd, const char *path, size_t *length) {
  *length = zx_posix_image_size(fd, path);
  return zx_posix_map_sized(fd, path, *length);
}

static inline void zx_posix_load_image(ZxRuntime *r, int fd, const char *path,
                                       const ZxImageBindings *bindings) {
  size_t length = zx_posix_image_size(fd, path);
  /* The eager decoder retains no input. For a small image one read avoids
     setting up, faulting and tearing down a temporary file mapping. */
  unsigned char small[4096];
  if (length <= sizeof small) {
    for (size_t at = 0; at < length;) {
      ssize_t n = pread(fd, small + at, length - at, (off_t)at);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        close(fd);
        zx_error("cannot read %s", path);
      }
      at += (size_t)n;
    }
    close(fd);
    zx_load_image(r, small, length, NULL, bindings);
    return;
  }
  void *bytes = zx_posix_map_sized(fd, path, length);
  zx_load_image(r, bytes, length, NULL, bindings);
  munmap(bytes, length);
}

#endif
