/* Camera settings commands via the ctrl fifo - handled both while idle and
 * inside a talk session. Payload formats per kasoo opcode docs:
 *   night <0-3>       -> 0x7a2 1B: 0=off 1=yellow 2=orange 3=red
 *   lullaby <track>   -> 0x735 8B [0, track]; tracks 0-9 (see LULLABY list)
 *   lullabystop       -> 0x735 8B [0, -1]
 *   nv <0|1|2>        -> 0x715 8B [0, mode]; 0=Auto 1=On(IR) 2=Off
 *                        (briefly drops video while the ISP reconfigures)
 *   nightrgb R G B    -> 0x7d4 8B {0x20, R, G, B, 0,0,0,0} (NEW family RGB)
 *   nlnew <0|1>       -> 0x7d4 8B {state, 0,0,0,0,0,0,0} (NEW family on/off)
 *   nlbright c level  -> 0x7c8 2B {custom, level} (shape unconfirmed)
 *   nltimer en mins   -> 0x7cc 2B {enabled, minutes} (shape unconfirmed)
 *   nlpattern <byte>  -> 0x7d4 8B {byte,0,0,0,0,0,0,0} (experimental pattern
 *                        probe - fixed-colour/pattern variants dispatch here
 *                        with their own first byte, values unknown)
 *   tz <offset_min>   -> 0x3a2 16B {16, 1, offset_min, 0} (experimental SET
 *                        probe; the app only ever GETs 0x3a0)
 *   vol <0-5>         -> 0x733 GET + 0x731 SET (speaker/lullaby volume, RMW)
 *   lulltimer <mins>  -> 0x733 GET + 0x731 SET (auto-off 0/15/30/45/60 min)
 *   led <0|1>         -> 0x711 8B int@4 = 1-off/0-on (online status LED)
 *   dst <0|1>         -> 0x727 8B {0, on} (daylight saving)
 *   motion <0|25|50|75> rec -> 0x7a6 12B {sens, record-flag, 0}
 *   sound <0|1>       -> 0x7b2 16B {on/off}
 *   tempdet en maxC10 minC10 -> 0x74d 12B {enable, max, min} (x10 degC)
 *   quality <1|2>     -> 0x320 8B {0, byte@4=quality} (1=720p 2=1080p)
 *   get <name>        -> GET params|led|motion|sound|temp|quality|daynight|
 *                        night|dst|tz; reply logged to stderr
 *   raw <hexop> <hex> -> arbitrary IOCtrl probe (payload <= 64 bytes)
 * Returns 1 when the line was consumed as a settings command. */

/* Read-modify-write of the consolidated params: GET 0x733 (reply 0x734 =
 * 9x int32: @0 tempC @4 track @8 tempF @12 lullaby timer s @16 sound sens
 * @20 speaker volume @24 motion sens @28 opaque @32 flag), then SET 0x731
 * (24B: word0=0, word1=timer, word2=volume, word3=sound sens [ignored by
 * the camera], word4=motion sens, word5=opaque - unchanged fields echo the
 * values just read). field: 0 = volume, 1 = lullaby timer. */
static int params_rmw(talk_ctx_t *ctx, int field, int value) {
  char ibuf[128];
  int n = 0;
  char req[4] = {0};
  int rc = ctx->send_ioctl(ctx->av, 0x733, req, 4);
  LOG("talk: ctrl params GET 0x733 = %d", rc);
  if (wait_ioctl(ctx, 0x734, ibuf, sizeof(ibuf), &n, 40) < 0 || n < 36) {
    LOG("talk: no 0x734 params reply - aborting SET");
    return -1;
  }
  const int32_t *pp = (const int32_t *)ibuf;
  uint8_t pl[24];
  memset(pl, 0, sizeof(pl));
  *(int32_t *)(pl + 0) = 0;
  *(int32_t *)(pl + 4) = field == 1 ? value : pp[3];
  *(int32_t *)(pl + 8) = field == 0 ? value : pp[5];
  *(int32_t *)(pl + 12) = pp[4];
  *(int32_t *)(pl + 16) = pp[6];
  *(int32_t *)(pl + 20) = pp[7];
  rc = ctx->send_ioctl(ctx->av, 0x731, (const char *)pl, 24);
  LOG("talk: ctrl params SET 0x731 (field=%d value=%d) = %d", field, value,
      rc);
  return rc;
}

/* `get <name>`: send the documented GET, wait for the reply, log it. */
static int handle_get_cmd(talk_ctx_t *ctx, const char *name) {
  static const struct {
    const char *name;
    uint32_t req;
    uint32_t reply;
    int req_len;
  } gets[] = {
      {"params", 0x733, 0x734, 4},   {"led", 0x709, 0x710, 8},
      {"motion", 0x7a4, 0x7a5, 4},   {"sound", 0x7b0, 0x7b1, 4},
      {"temp", 0x74b, 0x74c, 4},     {"quality", 0x322, 0x323, 8},
      {"daynight", 0x713, 0x714, 4}, {"night", 0x7a0, 0x7a1, 4},
      {"dst", 0x729, 0x730, 4},      {"tz", 0x3a0, 0x3a1, 268},
  };
  char ibuf[512];
  int n = 0;
  for (size_t i = 0; i < sizeof(gets) / sizeof(gets[0]); i++) {
    if (strcmp(name, gets[i].name) != 0)
      continue;
    uint8_t req[268];
    memset(req, 0, sizeof(req));
    if (gets[i].req_len == 8)
      *(int32_t *)req = 0; /* channel 0 */
    int rc = ctx->send_ioctl(ctx->av, gets[i].req, (const char *)req,
                             gets[i].req_len);
    LOG("talk: ctrl GET 0x%x (%s) = %d", gets[i].req, name, rc);
    if (wait_ioctl(ctx, gets[i].reply, ibuf, sizeof(ibuf), &n, 40) < 0) {
      LOG("talk: ctrl GET %s: no 0x%x reply", name, gets[i].reply);
      return 1;
    }
    char hx[256] = {0};
    int hn = n > 127 ? 127 : n;
    for (int k = 0; k < hn; k++)
      sprintf(hx + k * 2, "%02x", (uint8_t)ibuf[k]);
    LOG("talk: ctrl GET %s reply 0x%x len=%d payload=%s", name, gets[i].reply,
        n, hx);
    if (n >= 36 && gets[i].req == 0x733) {
      const int32_t *pp = (const int32_t *)ibuf;
      LOG("talk: params: tempC=%d tempF=%d track=%d timer=%ds sound_sens=%d "
          "volume=%d motion_sens=%d",
          pp[0], pp[2], pp[1], pp[3], pp[4], pp[5], pp[6]);
    }
    return 1;
  }
  LOG("talk: ctrl 'get %s' - unknown target", name);
  return 1;
}

/* Generic probe: "raw <opcode-hex> <payload-hex>" - for live-testing opcode
 * shapes that are not yet characterised (relay whitelist limits usage).
 * Sends the IOCtrl, then waits up to ~3 s for the reply (conventionally
 * op+1, but some firmware echoes op) and hex-dumps its payload.
 * Returns 1 if the line was a raw probe (sent or rejected), 0 otherwise. */
static int handle_raw_probe(talk_ctx_t *ctx, const char *line) {
  char hexop[16], hexpl[129] = {0};
  if (sscanf(line, "raw %15s %128s", hexop, hexpl) != 2)
    return 0;
  long op = strtol(hexop, NULL, 16);
  size_t hl = strlen(hexpl);
  if (op < 0 || op > 0xFFFFFFFFL || hl == 0 || hl > 128 || (hl % 2) != 0) {
    LOG("talk: ctrl '%s' - raw: bad opcode/payload", line);
    return 1;
  }
  uint8_t pl[64];
  for (size_t i = 0; i < hl / 2; i++) {
    char byte[3] = {hexpl[i * 2], hexpl[i * 2 + 1], 0};
    char *end = NULL;
    long bv = strtol(byte, &end, 16);
    if (end != byte + 2 || bv < 0 || bv > 255) {
      LOG("talk: ctrl '%s' - raw: bad opcode/payload", line);
      return 1;
    }
    pl[i] = (uint8_t)bv;
  }
  int rc = ctx->send_ioctl(ctx->av, (uint32_t)op, (const char *)pl, (int)hl / 2);
  LOG("talk: ctrl 'raw 0x%lx %s' - IOCtrl = %d", op, hexpl, rc);
  uint32_t expect = (uint32_t)op + 1;
  char ibuf[IOCTLQ_PAYLOAD_MAX];
  for (int i = 0; i < 30; i++) {
    uint32_t t = 0;
    int n = ioctlq_pop(&t, ibuf, sizeof(ibuf), 100);
    if (n < 0)
      continue;
    if (t == expect || t == (uint32_t)op) {
      static const char hx[] = "0123456789abcdef";
      char hex[2 * IOCTLQ_PAYLOAD_MAX + 1];
      for (int b = 0; b < n; b++) {
        hex[b * 2] = hx[(uint8_t)ibuf[b] >> 4];
        hex[b * 2 + 1] = hx[(uint8_t)ibuf[b] & 15];
      }
      hex[2 * n] = 0;
      LOG("talk: raw reply 0x%x len=%d data=%s", t, n, hex);
      break;
    }
    LOG("talk: raw wait: other IOCtrl type=0x%x len=%d", t, n);
  }
  return 1;
}

static int handle_setting_cmd(talk_ctx_t *ctx, const char *line) {
  int v;
  uint8_t p[8];
  if (sscanf(line, "night %d", &v) == 1 && v >= 0 && v <= 3) {
    memset(p, 0, sizeof(p));
    p[0] = (uint8_t)v;
    int rc = ctx->send_ioctl(ctx->av, 0x7a2, (const char *)p, 1);
    LOG("talk: ctrl '%s' - IOCtrl(0x7a2 night=%d) = %d", line, v, rc);
    return 1;
  }
  if (sscanf(line, "lullaby %d", &v) == 1 && v >= -1 && v <= 9) {
    memset(p, 0, sizeof(p));
    *(int32_t *)(p + 4) = v;
    int rc = ctx->send_ioctl(ctx->av, 0x735, (const char *)p, 8);
    LOG("talk: ctrl '%s' - IOCtrl(0x735 lullaby=%d) = %d", line, v, rc);
    return 1;
  }
  if (strcmp(line, "lullabystop") == 0) {
    memset(p, 0, sizeof(p));
    *(int32_t *)(p + 4) = -1;
    int rc = ctx->send_ioctl(ctx->av, 0x735, (const char *)p, 8);
    LOG("talk: ctrl 'lullabystop' - IOCtrl(0x735 stop) = %d", rc);
    return 1;
  }
  if (sscanf(line, "nv %d", &v) == 1 && v >= 0 && v <= 2) {
    memset(p, 0, sizeof(p));
    *(int32_t *)(p + 4) = v;
    int rc = ctx->send_ioctl(ctx->av, 0x715, (const char *)p, 8);
    LOG("talk: ctrl '%s' - IOCtrl(0x715 daynight=%d) = %d", line, v, rc);
    return 1;
  }
  /* NEW night-light family (0x7d4/0x7c8/0x7cc) - confirmed from the Baby Pro
   * app smali: sendIOCtrl(0x7d4, {0x20, R, G, B, ...}) with Color.red/green/
   * blue in that order. Payload shapes per kasoo 35-other-model-opcodes.md. */
  int r, g, b;
  if (sscanf(line, "nightrgb %d %d %d", &r, &g, &b) == 3 && r >= 0 && r <= 255 &&
      g >= 0 && g <= 255 && b >= 0 && b <= 255) {
    memset(p, 0, sizeof(p));
    p[0] = 0x20;
    p[1] = (uint8_t)r;
    p[2] = (uint8_t)g;
    p[3] = (uint8_t)b;
    int rc = ctx->send_ioctl(ctx->av, 0x7d4, (const char *)p, 8);
    LOG("talk: ctrl '%s' - IOCtrl(0x7d4 rgb) = %d", line, rc);
    return 1;
  }
  if (sscanf(line, "nlnew %d", &v) == 1 && (v == 0 || v == 1)) {
    memset(p, 0, sizeof(p));
    p[0] = (uint8_t)v;
    int rc = ctx->send_ioctl(ctx->av, 0x7d4, (const char *)p, 8);
    LOG("talk: ctrl '%s' - IOCtrl(0x7d4 new-light %s) = %d", line,
        v ? "on" : "off", rc);
    return 1;
  }
  {
    int custom, level;
    if (sscanf(line, "nlbright %d %d", &custom, &level) == 2 &&
        level >= 0 && level <= 255) {
      memset(p, 0, sizeof(p));
      p[0] = (uint8_t)(custom ? 1 : 0);
      p[1] = (uint8_t)level;
      int rc = ctx->send_ioctl(ctx->av, 0x7c8, (const char *)p, 2);
      LOG("talk: ctrl '%s' - IOCtrl(0x7c8 brightness) = %d", line, rc);
      return 1;
    }
    int en, mins;
    if (sscanf(line, "nltimer %d %d", &en, &mins) == 2 && mins >= 0 &&
        mins <= 1440) {
      memset(p, 0, sizeof(p));
      p[0] = (uint8_t)(en ? 1 : 0);
      p[1] = (uint8_t)mins;
      int rc = ctx->send_ioctl(ctx->av, 0x7cc, (const char *)p, 2);
      LOG("talk: ctrl '%s' - IOCtrl(0x7cc timer) = %d", line, rc);
      return 1;
    }
  }
  /* Night-light pattern probe (0x7d4): the app dispatches fixed-colour /
   * pattern variants here with their own first byte; the values are obfuscated
   * in the APK, so this is an experimental probe (see TODO.md §4). */
  if (sscanf(line, "nlpattern %d", &v) == 1 && v >= 0 && v <= 255) {
    memset(p, 0, sizeof(p));
    p[0] = (uint8_t)v;
    int rc = ctx->send_ioctl(ctx->av, 0x7d4, (const char *)p, 8);
    LOG("talk: ctrl '%s' - IOCtrl(0x7d4 pattern %d, experimental) = %d", line,
        v, rc);
    return 1;
  }
  /* Timezone SET probe (0x3a2): the app only ever GETs timezone (0x3a0), so
   * this mirrors the documented 0x3a1 reply shape {size=16, supported=1,
   * offset_min, tz_index} - experimental, ACK logged for live verification. */
  if (sscanf(line, "tz %d", &v) == 1 && v >= -840 && v <= 840) {
    uint8_t q[16];
    memset(q, 0, sizeof(q));
    *(int32_t *)(q + 0) = 16;  /* struct size */
    *(int32_t *)(q + 4) = 1;   /* supported */
    *(int32_t *)(q + 8) = v;   /* GMT offset in minutes */
    *(int32_t *)(q + 12) = 0;  /* tz index */
    int rc = ctx->send_ioctl(ctx->av, 0x3a2, (const char *)q, 16);
    LOG("talk: ctrl 'tz %d' - IOCtrl(0x3a2 tz, experimental) = %d", v, rc);
    char ibuf[64];
    int n = 0;
    if (wait_ioctl(ctx, 0x3a3, ibuf, sizeof(ibuf), &n, 20) < 0) {
      LOG("talk: tz: no 0x3a3 ACK");
    } else {
      LOG("talk: tz ACK 0x3a3 len=%d", n);
    }
    return 1;
  }
  /* Speaker volume / lullaby timer: read-modify-write via 0x733 -> 0x731. */
  if (sscanf(line, "vol %d", &v) == 1 && v >= 0 && v <= 5) {
    params_rmw(ctx, 0, v);
    return 1;
  }
  if (sscanf(line, "lulltimer %d", &v) == 1 &&
      (v == 0 || v == 15 || v == 30 || v == 45 || v == 60)) {
    params_rmw(ctx, 1, v * 60);
    return 1;
  }
  /* Online status LED (0x711): flag is "LED disabled" - 1 = off, 0 = on. */
  if (sscanf(line, "led %d", &v) == 1 && (v == 0 || v == 1)) {
    memset(p, 0, sizeof(p));
    *(int32_t *)(p + 4) = v ? 0 : 1;
    int rc = ctx->send_ioctl(ctx->av, 0x711, (const char *)p, 8);
    LOG("talk: ctrl '%s' - IOCtrl(0x711 led %s) = %d", line, v ? "on" : "off",
        rc);
    return 1;
  }
  /* Daylight saving (0x727): 8B {word0=0, word1=on/off}. */
  if (sscanf(line, "dst %d", &v) == 1 && (v == 0 || v == 1)) {
    memset(p, 0, sizeof(p));
    *(int32_t *)(p + 4) = v;
    int rc = ctx->send_ioctl(ctx->av, 0x727, (const char *)p, 8);
    LOG("talk: ctrl '%s' - IOCtrl(0x727 dst) = %d", line, rc);
    return 1;
  }
  /* Motion detection (0x7a6): 12B {sens 0/25/50/75, record-flag, 0}. */
  {
    int rec;
    if (sscanf(line, "motion %d %d", &v, &rec) == 2 &&
        (v == 0 || v == 25 || v == 50 || v == 75) && rec >= 0 && rec <= 1) {
      uint8_t q[12];
      memset(q, 0, sizeof(q));
      *(int32_t *)(q + 0) = v;
      *(int32_t *)(q + 4) = rec;
      int rc = ctx->send_ioctl(ctx->av, 0x7a6, (const char *)q, 12);
      LOG("talk: ctrl '%s' - IOCtrl(0x7a6 motion) = %d", line, rc);
      return 1;
    }
  }
  /* Sound detection (0x7b2): 16B {word0=on/off}. Sensitivity is parent-side
   * only and not writable through 0x731 on this camera. */
  if (sscanf(line, "sound %d", &v) == 1 && (v == 0 || v == 1)) {
    uint8_t q[16];
    memset(q, 0, sizeof(q));
    *(int32_t *)(q + 0) = v;
    int rc = ctx->send_ioctl(ctx->av, 0x7b2, (const char *)q, 16);
    LOG("talk: ctrl '%s' - IOCtrl(0x7b2 sound) = %d", line, rc);
    return 1;
  }
  /* Temperature alert thresholds (0x74d): 12B {enable, max, min} in 0.1 degC. */
  {
    int en, mx, mn;
    if (sscanf(line, "tempdet %d %d %d", &en, &mx, &mn) == 3 &&
        (en == 0 || en == 1) && mx >= 100 && mx <= 400 && mn >= 0 &&
        mn <= 300 && mn < mx) {
      uint8_t q[12];
      memset(q, 0, sizeof(q));
      *(int32_t *)(q + 0) = en;
      *(int32_t *)(q + 4) = mx;
      *(int32_t *)(q + 8) = mn;
      int rc = ctx->send_ioctl(ctx->av, 0x74d, (const char *)q, 12);
      LOG("talk: ctrl '%s' - IOCtrl(0x74d tempdet) = %d", line, rc);
      return 1;
    }
  }
  /* Video quality / resolution (0x320 SETSTREAMCTRL): 8B {channel, byte@4}. */
  if (sscanf(line, "quality %d", &v) == 1 && (v == 1 || v == 2)) {
    memset(p, 0, sizeof(p));
    p[4] = (uint8_t)v;
    int rc = ctx->send_ioctl(ctx->av, 0x320, (const char *)p, 8);
    LOG("talk: ctrl '%s' - IOCtrl(0x320 quality=%d) = %d", line, v, rc);
    return 1;
  }
  {
    char arg[16];
    if (sscanf(line, "get %15s", arg) == 1) {
      handle_get_cmd(ctx, arg);
      return 1;
    }
  }
  /* Generic probe: raw <opcode-hex> <payload-hex> (see handle_raw_probe). */
  if (handle_raw_probe(ctx, line))
    return 1;
  return 0;
}

