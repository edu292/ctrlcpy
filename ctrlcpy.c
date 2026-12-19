#include "io_utils.h"
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/poll.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#ifndef htole32
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define htole32(x) __builtin_bswap32((uint32_t)(x))
#else
#define htole32(x) ((uint32_t)(x))
#endif
#endif

constexpr char SOCKET_NAME[] = "ctrlcpy";
constexpr char REMOTE_PATH[] = "/data/local/tmp/ctrlcpy";
constexpr char GRABBER[] = "grabber";
constexpr char RUMBLE[] = "rumble.jar";
constexpr size_t MAX_RUMBLE_EFFECTS = 16;

static int uinput_fd = -1;
static int grabber_sock = -1;
static int grabber_fd = -1;

typedef struct {
  uint16_t strong;
  uint16_t weak;
} Effect;

void cleanup_and_exit([[maybe_unused]] int sig) {
  if (grabber_sock >= 0) {
    close(grabber_sock);
  }

  if (grabber_fd >= 0) {
    close(grabber_fd);
  }

  if (uinput_fd >= 0) {
    ioctl(uinput_fd, UI_DEV_DESTROY);
    close(uinput_fd);
  }

  _exit(0);
}

static bool adb_okay(int fd) {
  char status[4];
  if (!read_all(fd, status, 4)) {
    return false;
  }

  if (memcmp(status, "OKAY", 4) == 0) {
    return true;
  }

  if (memcmp(status, "FAIL", 4) == 0) {
    char len_hex[5] = {};
    if (read_all(fd, len_hex, 4)) {
      uint32_t msg_len = 0;
      sscanf(len_hex, "%04x", &msg_len);
      char err_msg[256];
      size_t to_read =
          msg_len < sizeof(err_msg) - 1 ? msg_len : sizeof(err_msg) - 1;
      if (read_all(fd, err_msg, to_read)) {
        err_msg[to_read] = '\0';
        fprintf(stderr, "ADB Error: %s\n", err_msg);
      }
    }
  }

  return false;
}

static bool adb_send_req(int fd, const char *service) {
  size_t len = strlen(service);
  if (len > 0xffff) {
    return false;
  }

  char header[5];
  snprintf(header, sizeof(header), "%04zx", len);
  struct iovec iov[2] = {
      {.iov_base = header, .iov_len = 4},
      {.iov_base = (void *)service, .iov_len = len},
  };

  return writev(fd, iov, 2) == (ssize_t)(4 + len) && adb_okay(fd);
}

static int adb_open(const char *service) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }

  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_port = htons(5037),
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
  };

  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      !adb_send_req(fd, "host:transport-any") ||
      (service && !adb_send_req(fd, service))) {
    close(fd);
    return -1;
  }

  return fd;
}

static int adb_exec(const char *cmd, bool sync) {
  char service[256];
  snprintf(service, sizeof(service), "exec:%s", cmd);
  int fd = adb_open(service);
  if (fd < 0) {
    return -1;
  }

  if (sync) {
    char buf[128];
    read_all(fd, buf, sizeof(buf));
    close(fd);
    return 0;
  }

  return fd;
}

static bool adb_push(const char *local_path, const char *remote_path,
                     uint32_t mode) {
  int local_fd = open(local_path, O_RDONLY);
  if (local_fd < 0) {
    return false;
  }

  int fd = adb_open("sync:");
  if (fd < 0) {
    close(local_fd);
    return false;
  }

  char target[256];
  int target_len =
      snprintf(target, sizeof(target), "%s,%o", remote_path, mode & 0777);
  uint32_t target_len_le = htole32((uint32_t)target_len);

  struct iovec send_hdr[3] = {
      {.iov_base = (void *)"SEND", .iov_len = 4},
      {.iov_base = &target_len_le, .iov_len = 4},
      {.iov_base = target, .iov_len = (size_t)target_len},
  };
  if (writev(fd, send_hdr, 3) < 0) {
    goto err;
  }

  char chunk[64 * 1024];
  ssize_t n;
  while ((n = read(local_fd, chunk, sizeof(chunk))) > 0) {
    uint32_t chunk_len_le = htole32((uint32_t)n);
    struct iovec data_iov[3] = {
        {.iov_base = (void *)"DATA", .iov_len = 4},
        {.iov_base = &chunk_len_le, .iov_len = 4},
        {.iov_base = chunk, .iov_len = (size_t)n},
    };
    if (writev(fd, data_iov, 3) < 0) {
      goto err;
    }
  }
  close(local_fd);
  local_fd = -1;

  uint32_t now_le = htole32((uint32_t)time(NULL));
  struct iovec done_iov[2] = {
      {.iov_base = (void *)"DONE", .iov_len = 4},
      {.iov_base = &now_le, .iov_len = 4},
  };
  if (writev(fd, done_iov, 2) < 0) {
    close(fd);
    return false;
  }

  bool ok = adb_okay(fd);
  close(fd);
  return ok;

err:
  if (local_fd >= 0) {
    close(local_fd);
  }
  close(fd);
  return false;
}

static void setup_abs(int fd, uint16_t code, int32_t min, int32_t max,
                      int32_t flat) {
  ioctl(fd, UI_SET_ABSBIT, code);
  struct uinput_abs_setup s = {
      .code = code,
      .absinfo = {.minimum = min, .maximum = max, .flat = flat},
  };
  ioctl(fd, UI_ABS_SETUP, &s);
}

int create_uinput_device(void) {
  int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK);
  if (fd < 0) {
    perror("Failed to open /dev/uinput");
    return -1;
  }

  ioctl(fd, UI_SET_EVBIT, EV_KEY);
  constexpr int buttons[] = {
      BTN_A,   BTN_B,      BTN_X,     BTN_Y,    BTN_TL,     BTN_TR,     BTN_TL2,
      BTN_TR2, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR,
  };
  for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
    ioctl(fd, UI_SET_KEYBIT, buttons[i]);
  }

  ioctl(fd, UI_SET_EVBIT, EV_ABS);
  struct {
    uint16_t code;
    int32_t min, max, flat;
  } axes[] = {
      {ABS_X, -127, 127, 15},  {ABS_Y, -127, 127, 15},  {ABS_Z, -127, 127, 15},
      {ABS_RZ, -127, 127, 15}, {ABS_BRAKE, 0, 255, 15}, {ABS_GAS, 0, 255, 15},
      {ABS_HAT0X, -1, 1, 0},   {ABS_HAT0Y, -1, 1, 0},
  };
  for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); i++) {
    setup_abs(fd, axes[i].code, axes[i].min, axes[i].max, axes[i].flat);
  }

  ioctl(fd, UI_SET_EVBIT, EV_FF);
  ioctl(fd, UI_SET_FFBIT, FF_RUMBLE);

  ioctl(fd, UI_SET_EVBIT, EV_SYN);

  struct uinput_setup usetup = {
      .id = {.bustype = BUS_USB, .vendor = 0x1234, .product = 0x5678},
      .name = "ctrlcpy",
      .ff_effects_max = MAX_RUMBLE_EFFECTS,
  };

  if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
    close(fd);
    return -1;
  }

  return fd;
}

bool handle_uinput_event(Effect effects_table[MAX_RUMBLE_EFFECTS]) {
  static const Effect cancel = {.weak = 0, .strong = 0};
  struct input_event ev;
  read(uinput_fd, &ev, sizeof(ev));

  switch (ev.type) {
  case EV_UINPUT:
    switch (ev.code) {
    case UI_FF_UPLOAD:
      struct uinput_ff_upload upload = {.request_id = (unsigned)ev.value};
      ioctl(uinput_fd, UI_BEGIN_FF_UPLOAD, &upload);
      effects_table[upload.effect.id] = (Effect){
          .weak = upload.effect.u.rumble.weak_magnitude,
          .strong = upload.effect.u.rumble.strong_magnitude,
      };
      upload.retval = 0;
      ioctl(uinput_fd, UI_END_FF_UPLOAD, &upload);
      break;
    case UI_FF_ERASE:
      struct uinput_ff_erase erase = {.request_id = (unsigned)ev.value};
      ioctl(uinput_fd, UI_BEGIN_FF_ERASE, &erase);
      erase.retval = 0;
      ioctl(uinput_fd, UI_END_FF_ERASE, &erase);
      break;
    }
    break;
  case EV_FF:
    const Effect *effect = ev.value == 0 ? &cancel : &effects_table[ev.code];
    if (!write_all(grabber_sock, effect, sizeof(Effect))) {
      return false;
    }
  }

  return true;
}

int main(void) {
  signal(SIGINT, cleanup_and_exit);
  signal(SIGTERM, cleanup_and_exit);

  if ((uinput_fd = create_uinput_device()) < 0) {
    return EXIT_FAILURE;
  }

  char mkdir_cmd[128];
  snprintf(mkdir_cmd, sizeof(mkdir_cmd), "mkdir -p %s", REMOTE_PATH);
  if (adb_exec(mkdir_cmd, true) < 0) {
    fprintf(stderr, "Failed to create remote directory: %s\n", REMOTE_PATH);
    cleanup_and_exit(1);
  }

  char remote_grabber[128];
  char remote_rumble[128];
  snprintf(remote_grabber, sizeof(remote_grabber), "%s/%s", REMOTE_PATH,
           GRABBER);
  snprintf(remote_rumble, sizeof(remote_rumble), "%s/%s", REMOTE_PATH, RUMBLE);

  if (!adb_push(GRABBER, remote_grabber, 0755) ||
      !adb_push(RUMBLE, remote_rumble, 0444)) {
    fprintf(stderr, "Failed to push files to %s\n", REMOTE_PATH);
    cleanup_and_exit(1);
  }
  adb_exec("cmd display power-off 0", true);

  char run_cmd[128];
  snprintf(run_cmd, sizeof(run_cmd), "%s/%s %s %s", REMOTE_PATH, GRABBER,
           SOCKET_NAME, RUMBLE);
  grabber_fd = adb_exec(run_cmd, false);
  if (grabber_fd < 0) {
    fprintf(stderr, "Failed to spawn grabber process on phone\n");
    cleanup_and_exit(1);
  }

  char ready_buf[128];
  ssize_t rlen = read(grabber_fd, ready_buf, sizeof(ready_buf) - 1);
  if (rlen <= 0 || strstr(ready_buf, "READY") == nullptr) {
    ready_buf[rlen > 0 ? rlen : 0] = '\0';
    fprintf(stderr, "Grabber failed to start: %s\n", ready_buf);
    cleanup_and_exit(1);
  }

  char sock_service[64];
  snprintf(sock_service, sizeof(sock_service), "localabstract:%s", SOCKET_NAME);
  grabber_sock = adb_open(sock_service);
  if (grabber_sock < 0) {
    fprintf(stderr, "Failed to connect to socket: %s\n", sock_service);
    cleanup_and_exit(1);
  }

  struct pollfd fds[] = {
      {.fd = grabber_sock, .events = POLLIN},
      {.fd = uinput_fd, .events = POLLIN},
      {.fd = grabber_fd, .events = POLLIN},
  };

  Effect effects_table[MAX_RUMBLE_EFFECTS];
  while (poll(fds, sizeof(fds) / sizeof(fds[0]), -1) > 0) {
    if (fds[0].revents & POLLIN) {
      struct input_event ev[64];
      ssize_t n = read(grabber_sock, ev, sizeof(ev));
      if (n <= 0) {
        perror("failed to read input_event from grabber");
        break;
      }

      if (!write_all(uinput_fd, ev, (size_t)n)) {
        perror("failed to forward input_event to uinput");
        break;
      }
    }

    if (fds[1].revents & POLLIN) {
      if (!handle_uinput_event(effects_table)) {
        break;
      }
    }

    if (fds[2].revents & POLLIN) {
      char err_buf[256];
      ssize_t n = read(grabber_fd, err_buf, sizeof(err_buf));
      if (n > 0) {
        write(STDERR_FILENO, err_buf, (size_t)n);
      } else {
        fds[2].fd = -1;
      }
    }

    if ((fds[0].revents | fds[1].revents | fds[2].revents) &
        (POLLERR | POLLHUP | POLLNVAL)) {
      break;
    }
  }

  cleanup_and_exit(0);
}
