#define LOG(fmt, ...) fprintf(stderr, "[bridge] " fmt "\n", ##__VA_ARGS__)
#define DIE(fmt, ...)                                                          \
  do {                                                                         \
    fprintf(stderr, "[bridge] FATAL: " fmt "\n", ##__VA_ARGS__);               \
    exit(1);                                                                   \
  } while (0)

/* Max frame size for avRecvFrame/decrypt_frame: 5 MiB covers the camera's
 * full-HD IDR frames with plenty of headroom. */
#define FRAME_BUF_SIZE (5 * 1024 * 1024)

static void *xdlopen(const char *path) {
  void *h = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
  if (!h)
    DIE("dlopen %s: %s", path, dlerror());
  LOG("dlopen ok: %s", path);
  return h;
}

static int find_lib_base_cb(struct dl_phdr_info *info, size_t sz, void *arg) {
  (void)sz; /* fixed by the dl_iterate_phdr ABI */
  void **out = arg;
  const char *needle = (const char *)out[1];
  if (info->dlpi_name && strstr(info->dlpi_name, needle)) {
    out[0] = (void *)(uintptr_t)info->dlpi_addr;
    return 1;
  }
  return 0;
}

/* Returns the runtime load base of the .so whose path contains `needle`,
 * or NULL if not found. Used to compute static-offset references into
 * libAVAPIs (e.g. the _DAT_0014d1c0 session-table global). */
static uint8_t *find_lib_base(const char *needle) {
  void *out[2] = {NULL, (void *)needle};
  dl_iterate_phdr(find_lib_base_cb, out);
  return (uint8_t *)out[0];
}

static void *xdlsym(void *h, const char *sym) {
  void *p = dlsym(h, sym);
  if (!p)
    DIE("dlsym %s: %s", sym, dlerror());
  return p;
}

/* Hex-print helper for protocol diagnostics. Key material is never logged
 * unless the operator explicitly opts in with VTECH_DEBUG_KEYS=1. */
static void hexlog(const char *label, const uint8_t *p, int n) {
  const char *enabled = getenv("VTECH_DEBUG_KEYS");
  if (!enabled || strcmp(enabled, "1") != 0)
    return;
  char buf[3 * 32 + 1] = {0};
  int show = n < 16 ? n : 16;
  for (int i = 0; i < show; i++)
    snprintf(buf + i * 3, 4, "%02x ", p[i]);
  LOG("%s [%dB]: %s%s", label, n, buf, n > 16 ? "..." : "");
}

