#include <stddef.h>
#include <unistd.h>

static inline bool read_all(int fd, void *buf, size_t len) {
  size_t received = 0;
  while (received < len) {
    ssize_t n = read(fd, (char *)buf + received, len - received);
    if (n <= 0) {
      return false;
    }

    received += (size_t)n;
  }

  return true;
}

static inline bool write_all(int fd, const void *buf, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = write(fd, (const char *)buf + sent, len - sent);
    if (n <= 0) {
      return false;
    }

    sent += (size_t)n;
  }

  return true;
}
