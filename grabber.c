#include "io_utils.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>

typedef AIBinder *(*AServiceManager_getService_t)(const char *instance);

constexpr int32_t USAGE_MEDIA = 19;
constexpr int32_t USAGE_FILTER_MATCH_ALL = -1;
constexpr int32_t SEM_MAGNITUDE_TYPE_EXTRA = 5;

typedef struct {
  int32_t tx_vibrate;
  int32_t tx_cancel;
  bool lazy_parcelable_len;
  bool samsung_magnitude;
} RumbleProfile;

typedef struct {
  void *lib;
  AIBinder *mgr;
  AIBinder *token;
  const RumbleProfile *profile;
  int32_t uid;
  bool active;
} RumbleState;

static const RumbleProfile kRumbleProfiles[] = {
    {8, 9, true, true},   // Samsung Android 13-16
    {8, 9, true, false},  // Stock AOSP Android 13-16
    {7, 8, false, false}, // Stock AOSP Android 12
};

static void *onCreate(void *args) { return args; }
static void onDestroy(void *userData) { (void)userData; }
static binder_status_t onTransact(AIBinder *binder, transaction_code_t code,
                                  const AParcel *in, AParcel *out) {
  (void)binder;
  (void)code;
  (void)in;
  (void)out;
  return STATUS_UNKNOWN_TRANSACTION;
}

static bool check_reply(AParcel *out, const char *label) {
  AStatus *status = nullptr;
  binder_status_t st = AParcel_readStatusHeader(out, &status);
  AParcel_delete(out);
  if (st != STATUS_OK || !status) {
    fprintf(stderr, "%s: readStatusHeader failed: %d\n", label, st);
    return false;
  }
  bool ok = AStatus_isOk(status);
  if (!ok) {
    const char *desc = AStatus_getDescription(status);
    fprintf(stderr, "%s failed: %s (ex=%d)\n", label,
            desc ? desc : "(no description)", AStatus_getExceptionCode(status));
    if (desc) {
      AStatus_deleteDescription(desc);
    }
  }
  AStatus_delete(status);
  return ok;
}

static bool rumble_vibrate(RumbleState *r, float amplitude,
                           int32_t duration_ms) {
  if (!r->mgr || !r->token || !r->profile) {
    return false;
  }

  AParcel *in = nullptr;
  AParcel *out = nullptr;
  if (AIBinder_prepareTransaction(r->mgr, &in) != STATUS_OK) {
    return false;
  }

  static const char opPkg[] = "com.android.shell";
  static const char segClass[] = "android.os.vibrator.StepSegment";
  static const char reason[] = "grabber";

  // vibrate(uid, deviceId, opPkg, effect, attrs, reason, token)
  AParcel_writeInt32(in, r->uid);
  AParcel_writeInt32(in, 0); // DEVICE_ID_DEFAULT
  AParcel_writeString(in, opPkg, (int32_t)(sizeof(opPkg) - 1));

  // CombinedVibration.Mono
  AParcel_writeInt32(in, 1); // non-null
  AParcel_writeInt32(in, 1); // PARCEL_TOKEN_MONO

  // VibrationEffect.Composed
  AParcel_writeInt32(in, 1); // PARCEL_TOKEN_COMPOSED
  AParcel_writeInt32(in, 1); // ArrayList size
  AParcel_writeInt32(in, 4); // VAL_PARCELABLE

  int32_t len_pos = -1;
  int32_t payload_start = -1;
  if (r->profile->lazy_parcelable_len) {
    len_pos = AParcel_getDataPosition(in);
    AParcel_writeInt32(in, 0);
    payload_start = AParcel_getDataPosition(in);
  }

  AParcel_writeString(in, segClass, (int32_t)(sizeof(segClass) - 1));
  AParcel_writeInt32(in, 3);         // StepSegment token
  AParcel_writeFloat(in, amplitude); // (0.0, 1.0]
  AParcel_writeFloat(in, 0.0F);      // frequencyHz
  AParcel_writeInt32(in, duration_ms);

  if (r->profile->lazy_parcelable_len) {
    int32_t payload_end = AParcel_getDataPosition(in);
    AParcel_setDataPosition(in, len_pos);
    AParcel_writeInt32(in, payload_end - payload_start);
    AParcel_setDataPosition(in, payload_end);
  }

  AParcel_writeInt32(in, -1); // mRepeatIndex
  if (r->profile->samsung_magnitude) {
    AParcel_writeInt32(in, -1); // mMagnitude
    AParcel_writeInt32(in, SEM_MAGNITUDE_TYPE_EXTRA);
  }

  // VibrationAttributes (flags = 0, empty tags)
  AParcel_writeInt32(in, 1); // non-null
  AParcel_writeInt32(in, USAGE_MEDIA);
  AParcel_writeInt32(in, 0); // mOriginalAudioUsage
  AParcel_writeInt32(in, 0); // mFlags
  AParcel_writeInt32(in, 0); // parcelableFlags & 1 == 0
  AParcel_writeInt32(in, 0); // empty String[]

  AParcel_writeString(in, reason, (int32_t)(sizeof(reason) - 1));
  AParcel_writeStrongBinder(in, r->token);

  if (AIBinder_transact(r->mgr, r->profile->tx_vibrate, &in, &out, 0) !=
      STATUS_OK) {
    if (out) {
      AParcel_delete(out);
    }
    return false;
  }

  bool ok = check_reply(out, "vibrate");
  if (ok) {
    r->active = true;
  }
  return ok;
}

static void rumble_cancel(RumbleState *r) {
  if (!r->mgr || !r->token || !r->profile) {
    return;
  }

  AParcel *in = nullptr;
  AParcel *out = nullptr;
  if (AIBinder_prepareTransaction(r->mgr, &in) != STATUS_OK) {
    return;
  }

  AParcel_writeInt32(in, USAGE_FILTER_MATCH_ALL);
  AParcel_writeStrongBinder(in, r->token);

  if (AIBinder_transact(r->mgr, r->profile->tx_cancel, &in, &out, 0) ==
      STATUS_OK) {
    check_reply(out, "cancelVibrate");
  } else if (out) {
    AParcel_delete(out);
  }
  r->active = false;
}

static void rumble_set(RumbleState *r, float amp) {
  if (amp <= 0.0F) {
    if (r->active) {
      rumble_cancel(r);
    }
  } else {
    rumble_vibrate(r, amp, 60000);
  }
}

static void rumble_cleanup(RumbleState *r) {
  if (r->active) {
    rumble_cancel(r);
  }
  if (r->token) {
    AIBinder_decStrong(r->token);
  }
  if (r->mgr) {
    AIBinder_decStrong(r->mgr);
  }
  if (r->lib) {
    dlclose(r->lib);
  }
  memset(r, 0, sizeof(*r));
}

static bool rumble_init(RumbleState *r) {
  memset(r, 0, sizeof(*r));
  r->uid = (int32_t)getuid();

  r->lib = dlopen("libbinder_ndk.so", RTLD_NOW);
  if (!r->lib) {
    fprintf(stderr, "rumble dlopen failed: %s\n", dlerror());
    goto err;
  }

  AServiceManager_getService_t getService =
      (AServiceManager_getService_t)dlsym(r->lib, "AServiceManager_getService");
  if (!getService) {
    fprintf(stderr, "rumble dlsym failed\n");
    goto err;
  }

  r->mgr = getService("vibrator_manager");
  if (!r->mgr) {
    fprintf(stderr, "vibrator_manager not found\n");
    goto err;
  }

  AIBinder_Class *mgr_cls = AIBinder_Class_define(
      "android.os.IVibratorManagerService", onCreate, onDestroy, onTransact);
  if (!AIBinder_associateClass(r->mgr, mgr_cls)) {
    fprintf(stderr, "rumble associateClass failed\n");
    goto err;
  }

  AIBinder_Class *tok_cls =
      AIBinder_Class_define("grabber.rumble", onCreate, onDestroy, onTransact);
  r->token = AIBinder_new(tok_cls, nullptr);
  if (!r->token) {
    fprintf(stderr, "rumble token alloc failed\n");
    goto err;
  }

  // Probe known parcel layouts
  for (size_t i = 0; i < sizeof(kRumbleProfiles) / sizeof(kRumbleProfiles[0]);
       i++) {
    r->profile = &kRumbleProfiles[i];
    if (rumble_vibrate(r, 0.01F, 1)) {
      r->active = false;
      return true;
    }
  }

  fprintf(stderr, "rumble: no matching parcel profile\n");
err:
  rumble_cleanup(r);
  return false;
}

static inline bool ev_has_key(const uint32_t *bits, size_t key) {
  return (bits[key / 32] & (1U << (key % 32))) != 0;
}

static bool is_gamepad(int fd) {
  uint32_t key_bits[10] = {0};
  if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
    return false;
  }
  return ev_has_key(key_bits, BTN_GAMEPAD);
}

static int find_and_grab_gamepad(void) {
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

static float compute_amplitude(uint16_t low_freq, uint16_t high_freq) {
  float low = (float)low_freq / 65535.0F;
  float high = (float)high_freq / 65535.0F;
  float amp = (low * 0.8F) + (high * 0.33F);
  return (amp > 1.0F) ? 1.0F : amp;
}

int main(int argc, char *argv[]) {
  int ret = EXIT_FAILURE;

  if (argc < 2) {
    fprintf(stderr, "Usage: %s <socket_name>\n", argv[0]);
    return EXIT_FAILURE;
  }

  const char *socket_name = argv[1];
  signal(SIGPIPE, SIG_IGN);

  int ev_fd = find_and_grab_gamepad();
  if (ev_fd < 0) {
    fprintf(stderr, "No gamepad found\n");
    return EXIT_FAILURE;
  }

  RumbleState rumble = {0};
  if (!rumble_init(&rumble)) {
    fprintf(stderr, "Warning: rumble disabled\n");
  }

  int server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_fd < 0) {
    perror("server_socket");
    goto err_rumble;
  }

  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  addr.sun_path[0] = '\0';
  size_t name_len = strlen(socket_name);
  memcpy(&addr.sun_path[1], socket_name, name_len);

  socklen_t addr_len = offsetof(struct sockaddr_un, sun_path) + 1 + name_len;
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

  uint16_t cmd[2];
  while (poll(fds, 2, -1) > 0) {
    if (fds[0].revents & POLLIN) {
      struct input_event ev[64];
      ssize_t n = read(ev_fd, ev, sizeof(ev));
      if (n > 0 && !write_all(client_fd, ev, (size_t)n)) {
        perror("write input_event");
        break;
      }
    }

    if (fds[1].revents & POLLIN) {
      ssize_t n = read(client_fd, cmd, sizeof(cmd));
      if (n <= 0) {
        break;
      }
      rumble_set(&rumble, compute_amplitude(cmd[0], cmd[1]));
    }

    if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
      break;
    }
  }

  ret = EXIT_SUCCESS;
  close(client_fd);
  goto err_rumble;

err_server:
  close(server_fd);
err_rumble:
  rumble_cleanup(&rumble);
  ioctl(ev_fd, EVIOCGRAB, 0);
  close(ev_fd);
  return ret;
}
