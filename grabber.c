#include "io_utils.h"
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static inline bool ev_has_key(const uint32_t *bits, size_t key) {
  return (bits[key / 32] & (1U << (key % 32))) != 0;
}

static bool is_gamepad(int fd) {
  uint32_t key_bits[10] = {};

  if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
    return false;
  }

  return ev_has_key(key_bits, BTN_GAMEPAD);
}

int find_and_grab_gamepad(void) {
  char path[32];

  for (int i = 0; i < 32; i++) {
    snprintf(path, sizeof(path), "/dev/input/event%d", i);

    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
      continue;
    }

    if (is_gamepad(fd) && ioctl(fd, EVIOCGRAB, 1) == 0) {
      int flags = fcntl(fd, F_GETFL, 0);
      fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
      return fd;
    }

    close(fd);
  }

  return -1;
}

static uint8_t compute_amplitude(uint16_t low_freq, uint16_t high_freq) {
  uint8_t low_msb = low_freq >> 8;
  uint8_t high_msb = high_freq >> 8;
  uint32_t amp = (uint32_t)((low_msb * 0.8) + (high_msb * 0.33));
  return (amp > 255) ? 255 : (uint8_t)amp;
}

static int spawn_rumble(const char *name, pid_t *out_pid) {
  int pipefd[2];
  if (pipe(pipefd) < 0) {
    return -1;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return -1;
  }

  if (pid == 0) {
    close(pipefd[1]);
    if (dup2(pipefd[0], STDIN_FILENO) < 0) {
      perror("rumble_dup2");
      _exit(127);
    }
    close(pipefd[0]);

    char self_path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (len < 0) {
      perror("rumble readlink");
      _exit(127);
    }
    self_path[len] = '\0';

    char *slash = strrchr(self_path, '/');
    if (slash) {
      *slash = '\0';
    }

    char classpath[PATH_MAX + 32];
    snprintf(classpath, sizeof(classpath), "%s/%s", self_path, name);

    if (setenv("CLASSPATH", classpath, 1) < 0) {
      perror("rumble setenv");
      _exit(127);
    }

    execl("/system/bin/app_process", "app_process", "/", "Rumble", nullptr);
    perror("rumble execl");
    _exit(127);
  }

  close(pipefd[0]);
  int flags = fcntl(pipefd[1], F_GETFL, 0);
  if (flags >= 0) {
    fcntl(pipefd[1], F_SETFL, flags | O_NONBLOCK);
  }

  *out_pid = pid;
  return pipefd[1];
}

int main(int argc, char *argv[]) {
  bool ok = false;

  if (argc < 3) {
    fprintf(stderr, "Usage: %s <socket_name> <rumble_jar>\n", argv[0]);
    goto exit;
  }

  const char *socket_name = argv[1];
  const char *rumble_jar = argv[2];

  signal(SIGPIPE, SIG_IGN);

  int ev_fd = find_and_grab_gamepad();
  if (ev_fd < 0) {
    fprintf(stderr, "No gamepad found\n");
    goto exit;
  }

  pid_t rumble_pid = -1;
  int rumble_fd = spawn_rumble(rumble_jar, &rumble_pid);
  if (rumble_fd < 0) {
    perror("spawn_rumble");
    goto err_ev;
  }

  int server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_fd < 0) {
    perror("server_socket");
    goto err_rumble;
  }

  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  addr.sun_path[0] = '\0';
  size_t socket_name_len = strlen(socket_name);
  memcpy(&addr.sun_path[1], socket_name, socket_name_len);

  socklen_t addr_len =
      offsetof(struct sockaddr_un, sun_path) + 1 + socket_name_len;
  if (bind(server_fd, (struct sockaddr *)&addr, addr_len) < 0 ||
      listen(server_fd, 1) < 0) {
    perror("bind/listen");
    goto err_server;
  }

  static const char READY[] = "READY";
  write(STDOUT_FILENO, READY, sizeof(READY));

  int client_fd = accept(server_fd, nullptr, nullptr);
  close(server_fd);
  if (client_fd < 0) {
    perror("accept");
    goto err_rumble;
  }

  struct pollfd fds[2] = {
      {.fd = ev_fd, .events = POLLIN},
      {.fd = client_fd, .events = POLLIN},
  };

  uint16_t rumble[2];

  while (poll(fds, 2, -1) > 0) {
    if (fds[0].revents & POLLIN) {
      struct input_event ev[64];
      ssize_t n = read(ev_fd, ev, sizeof(ev));
      if (n > 0) {
        if (!write_all(client_fd, ev, (size_t)n)) {
          perror("write input_event");
          break;
        }
      }
    }

    if (fds[1].revents & POLLIN) {
      ssize_t n = read(client_fd, rumble, sizeof(rumble));
      if (n <= 0) {
        perror("rumble read");
        break;
      }

      uint8_t amp = compute_amplitude(rumble[0], rumble[1]);
      if (write(rumble_fd, &amp, sizeof(amp)) != 1) {
        perror("rumble write");
      }
    }

    if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
      break;
    }
  }

  ok = true;
  close(client_fd);
  goto err_rumble;

err_server:
  close(server_fd);
err_rumble:
  close(rumble_fd);
  waitpid(rumble_pid, nullptr, 0);
err_ev:
  ioctl(ev_fd, EVIOCGRAB, 0);
  close(ev_fd);
exit:
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
