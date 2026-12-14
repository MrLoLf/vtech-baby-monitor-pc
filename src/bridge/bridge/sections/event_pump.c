/* ---- Unsolicited-IOCtrl event pump ----
 *
 * Once started (main, after the handshake/diagnostic recv sites), a single
 * pump thread is the EXCLUSIVE owner of avRecvIOCtrl on the AV handle. It
 * decodes the camera's unsolicited pushes (kasoo 60-event-channel.md and
 * 30-opcode-reference.md):
 *   0x1fff  EVENT_REPORT  24B: unix_ts@8, event_code@16
 *           (0x01 motion, 0x15 sound, 0x16 temp too high, 0x17 temp too low)
 *           -> LOG("EVENT motion|sound|temp_high|temp_low ...") which is the
 *              telemetry.py EVENT_RE contract (data/events.jsonl + MQTT +
 *              automations).
 *   0x7ac   state-change notify  24B: int@0 subtype, int@4 new value.
 *   0x738   temperature notify   12B: int@0 C, int@4 F, int@8 state
 *           (0 in range, 1 too hot, 2 too cold).
 *   0x785   day/night state      4B:  int@0 1=night/IR, 0=day.
 * Everything else (reply acks for our GETs/SETs, 0x32b audio-format, ...) is
 * queued for wait_ioctl / the talk-session drains, which pop instead of
 * calling avRecvIOCtrl themselves (two threads may not share the recv).
 */
#define IOCTLQ_PAYLOAD_MAX 512
#define IOCTLQ_CAP 32

typedef struct {
  uint32_t opcode;
  int len;
  char payload[IOCTLQ_PAYLOAD_MAX];
} ioctlq_item_t;

static ioctlq_item_t g_iq[IOCTLQ_CAP];
static int g_iq_head = 0, g_iq_tail = 0, g_iq_count = 0;
static pthread_mutex_t g_iq_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_iq_cv = PTHREAD_COND_INITIALIZER;
static volatile int g_iq_stop = 0;

static void ioctlq_push(uint32_t op, const char *pl, int len) {
  pthread_mutex_lock(&g_iq_mtx);
  if (g_iq_count == IOCTLQ_CAP) {
    /* Queue full: drop the oldest entry. */
    g_iq_head = (g_iq_head + 1) % IOCTLQ_CAP;
    g_iq_count--;
  }
  ioctlq_item_t *it = &g_iq[g_iq_tail];
  it->opcode = op;
  it->len = len > IOCTLQ_PAYLOAD_MAX ? IOCTLQ_PAYLOAD_MAX : len;
  if (it->len > 0)
    memcpy(it->payload, pl, (size_t)it->len);
  g_iq_tail = (g_iq_tail + 1) % IOCTLQ_CAP;
  g_iq_count++;
  pthread_cond_signal(&g_iq_cv);
  pthread_mutex_unlock(&g_iq_mtx);
}

/* Pop the next queued IOCtrl, waiting up to timeout_ms. Returns payload
 * length (>= 0, truncated to bufsz) or -1 on timeout/stop. */
static int ioctlq_pop(uint32_t *op, char *buf, int bufsz, int timeout_ms) {
  pthread_mutex_lock(&g_iq_mtx);
  /* Compute ONE absolute deadline: recomputing it per loop iteration would
   * make cond_timedwait restart on every ETIMEDOUT and never expire. */
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += timeout_ms / 1000;
  ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec++;
    ts.tv_nsec -= 1000000000L;
  }
  while (g_iq_count == 0 && !g_iq_stop) {
    if (pthread_cond_timedwait(&g_iq_cv, &g_iq_mtx, &ts) == ETIMEDOUT)
      break;
  }
  if (g_iq_count == 0) {
    pthread_mutex_unlock(&g_iq_mtx);
    return -1;
  }
  ioctlq_item_t *it = &g_iq[g_iq_head];
  *op = it->opcode;
  int n = it->len < bufsz ? it->len : bufsz;
  if (n > 0)
    memcpy(buf, it->payload, (size_t)n);
  g_iq_head = (g_iq_head + 1) % IOCTLQ_CAP;
  g_iq_count--;
  pthread_mutex_unlock(&g_iq_mtx);
  return n;
}

typedef struct {
  void *libAV;
  int av;
} ioctl_pump_ctx_t;

static void *ioctl_pump_fn(void *arg) {
  ioctl_pump_ctx_t *p = (ioctl_pump_ctx_t *)arg;
  av_recv_ioctl_fn recv = (av_recv_ioctl_fn)dlsym(p->libAV, "avRecvIOCtrl");
  if (!recv) {
    LOG("event pump: avRecvIOCtrl missing - disabled");
    return NULL;
  }
  char buf[IOCTLQ_PAYLOAD_MAX];
  LOG("event pump: started");
  while (!g_iq_stop) {
    uint32_t t = 0;
    int n = recv(p->av, &t, buf, sizeof(buf), 100);
    if (n <= 0)
      continue;
    if (t == 0x1fff && n >= 20) {
      int32_t ts = *(int32_t *)(buf + 8);
      int32_t code = *(int32_t *)(buf + 16);
      const char *name = code == 0x01 ? "motion"
                         : code == 0x15 ? "sound"
                         : code == 0x16 ? "temp_high"
                         : code == 0x17 ? "temp_low"
                                        : "unknown";
      LOG("EVENT %s code=0x%x ts=%d", name, code, ts);
    } else if (t == 0x7ac && n >= 8) {
      LOG("EVENT state subtype=%d value=%d", *(int32_t *)buf,
          *(int32_t *)(buf + 4));
    } else if (t == 0x738 && n >= 12) {
      LOG("EVENT temp tempC=%d tempF=%d state=%d", *(int32_t *)buf,
          *(int32_t *)(buf + 4), *(int32_t *)(buf + 8));
    } else if (t == 0x785 && n >= 4) {
      LOG("EVENT daynight night=%d", *(int32_t *)buf);
    } else {
      ioctlq_push(t, buf, n);
    }
  }
  LOG("event pump: stopped");
  return NULL;
}

/* Bounded IOCtrl reply wait: pop up to `tries` x 50 ms from the event-pump
 * queue looking for the reply opcode `expect`; logs anything else that shows
 * up. Returns payload length (>= 0) or -1. */
static int wait_ioctl(talk_ctx_t *ctx, uint32_t expect, char *ibuf, int ibsz,
                      int *out_len, int tries) {
  (void)ctx;
  for (int i = 0; i < tries; i++) {
    uint32_t t = 0;
    int n = ioctlq_pop(&t, ibuf, ibsz, 50);
    if (n < 0)
      continue;
    if (t == expect) {
      *out_len = n;
      return n;
    }
    LOG("talk: ctrl-wait IOCtrl type=0x%x len=%d", t, n);
  }
  return -1;
}

/* Pop up to `iters` x 50 ms from the event-pump queue and log every reply
 * (first 24 payload bytes, hex). Used after steps that are expected to make
 * the camera answer something unsolicited (SPEAKERSTART, avServStartEx,
 * baseline). Returns the number of replies logged. */
static int drain_log_ioctl(const char *tag, int iters) {
  int seen = 0;
  char ibuf[IOCTLQ_PAYLOAD_MAX];
  for (int i = 0; i < iters; i++) {
    uint32_t t = 0;
    int n = ioctlq_pop(&t, ibuf, sizeof(ibuf), 50);
    if (n <= 0)
      continue;
    char hx[64] = {0};
    int hn = n > 24 ? 24 : n;
    for (int k = 0; k < hn; k++)
      sprintf(hx + k * 2, "%02x", (uint8_t)ibuf[k]);
    LOG("talk: %s type=0x%x len=%d payload=%s", tag, t, n, hx);
    seen++;
  }
  return seen;
}

