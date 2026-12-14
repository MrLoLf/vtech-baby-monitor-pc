/* VTech Baby Pro native bridge (Android arm64).
 *
 * Uses the official VTech app's TUTK SDK 4.x via dlopen + libsodium for
 * the camera-side X25519 + ChaCha20-Poly1305 handshake.
 *
 */
#define _GNU_SOURCE
#include "vtech_native.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- TUTK SDK license key ----
 *
 * The TUTK SDK requires a vendor-issued license key. We load it at
 * runtime from a file path supplied via VTECH_LICENSE_KEY_FILE.
 *
 * Obtain the key only from software you are lawfully entitled to inspect.
 * This repository never ships vendor keys, credentials, or proprietary SDK
 * binaries. */
/* Parse the license-key file. Accepts either:
 *   - a raw single-line key, OR
 *   - a dotenv-style annotated file with `# comments`, blank lines, and
 *     a `LICENSE_KEY=VALUE` (or `KEY=VALUE`) entry, optionally quoted.
 * Returns malloc'd key string; caller frees. NULL on any error. */
static char *load_license_key(const char *path) {
  FILE *fp = fopen(path, "r");
  if (!fp)
    return NULL;
  char line[4096];
  char *result = NULL;
  while (fgets(line, sizeof(line), fp)) {
    /* Skip leading whitespace, comment lines, blank lines */
    char *p = line;
    while (*p == ' ' || *p == '\t')
      p++;
    if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0')
      continue;

    /* Strip trailing whitespace */
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ' ||
                     p[n - 1] == '\t')) {
      p[--n] = '\0';
    }
    if (n == 0)
      continue;

    /* Accept explicit dotenv-style prefixes, but preserve '=' padding in a
     * raw license string. */
    char *value = p;
    if (strncmp(p, "LICENSE_KEY=", 12) == 0)
      value = p + 12;
    else if (strncmp(p, "KEY=", 4) == 0)
      value = p + 4;

    /* Strip surrounding double or single quotes. */
    size_t vlen = strlen(value);
    if (vlen >= 2 && (value[0] == '"' || value[0] == '\'') &&
        value[vlen - 1] == value[0]) {
      value[vlen - 1] = '\0';
      value++;
    }

    result = strdup(value);
    break;
  }
  fclose(fp);
  return result;
}

/* ---- Resolved SDK function pointers ---- */
typedef int (*set_license_fn)(const char *);
typedef int (*iotc_init_fn)(uint32_t);
typedef int (*iotc_schl_init_fn)(void);
typedef int (*av_init_fn)(int);
typedef int (*iotc_get_sid_fn)(void);
typedef int (*iotc_connect_fn)(const char *, int);

typedef struct {
  uint32_t size;            /* 0x00, =0x38 */
  uint32_t iotc_session_id; /* 0x04 */
  uint8_t iotc_channel_id;  /* 0x08 */
  uint8_t _pad0[3];
  uint32_t timeout_sec;      /* 0x0c */
  char *account_or_identity; /* 0x10 */
  char *password_or_token;   /* 0x18 */
  uint32_t resend;           /* 0x20 */
  uint32_t security_mode;    /* 0x24 */
  uint32_t auth_type;        /* 0x28 */
  uint32_t sync_recv_data;   /* 0x2c */
  char *dtls_cipher_suites;  /* 0x30 */
} AvClientStartInArgs;

typedef struct {
  uint32_t size; /* =0x18 */
  uint32_t server_type;
  uint32_t resend;
  uint32_t two_way_streaming;
  uint32_t sync_recv_data;
  uint32_t security_mode;
} AvClientStartOutArgs;

typedef int (*av_client_start_ex_fn)(AvClientStartInArgs *,
                                     AvClientStartOutArgs *);
typedef int (*av_send_ioctl_fn)(int, uint32_t, const char *, int);
typedef int (*av_recv_ioctl_fn)(int, uint32_t *, char *, int, uint32_t);
typedef int (*av_recv_frame2_fn)(int, char *, int, void *, void *, char *, int,
                                 uint32_t *, void *);
typedef int (*av_recv_audio_fn)(int, char *, int, char *, int, unsigned int *);

/* ---- libsodium typedefs ----
 * Standard libsodium signatures. We dlopen libsodium.so (pulled from the apk
 * - vanilla build) so we don't depend on bionic having it. */
typedef int (*sodium_init_fn)(void);
typedef int (*crypto_kx_keypair_fn)(unsigned char *pk, unsigned char *sk);
typedef int (*crypto_scalarmult_fn)(unsigned char *q, const unsigned char *n,
                                    const unsigned char *p);
typedef int (*crypto_auth_hmacsha256_fn)(unsigned char *out,
                                         const unsigned char *in,
                                         unsigned long long inlen,
                                         const unsigned char *k);
typedef int (*crypto_stream_chacha20_ietf_xor_fn)(unsigned char *c,
                                                  const unsigned char *m,
                                                  unsigned long long mlen,
                                                  const unsigned char *n,
                                                  const unsigned char *k);
typedef int (*crypto_aead_chacha20poly1305_ietf_decrypt_fn)(
    unsigned char *m, unsigned long long *mlen_p, unsigned char *nsec,
    const unsigned char *c, unsigned long long clen, const unsigned char *ad,
    unsigned long long adlen, const unsigned char *npub,
    const unsigned char *k);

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

/* Crypto context - populated after the 0x820/0x821 handshake. */
typedef struct {
  crypto_stream_chacha20_ietf_xor_fn chacha20_ietf_xor;
  crypto_aead_chacha20poly1305_ietf_decrypt_fn chacha20poly1305_decrypt;
  uint8_t prk[32]; /* HMAC-SHA256(salt=cam_salt, data=shared) */
  int ready;       /* 1 once prk is computed */
} crypto_ctx_t;

/* Decrypt one frame in-place (out buffer must hold at least frame_len-60
 * bytes). Returns plaintext length on success, <0 on failure. */
static int decrypt_frame(crypto_ctx_t *cc, const uint8_t *frame, int frame_len,
                         uint8_t *out, int out_cap) {
  if (frame_len < 60)
    return -1;                 /* must hold key+nonce+tag */
  int ct_len = frame_len - 60; /* ciphertext length, sans tag */
  if (ct_len + 16 > out_cap)
    return -2; /* output buffer too small */

  const uint8_t *enc_key = frame + 0; /* [32B] XOR-encrypted ChaCha key */
  const uint8_t *nonce = frame + 32;  /* [12B] ChaCha20 nonce */
  const uint8_t *tag = frame + 44;    /* [16B] Poly1305 tag */
  const uint8_t *ct = frame + 60;     /* [N B] ciphertext */

  /* 1) Recover per-frame ChaCha20 key by XORing enc_key against a stream
   *    derived from PRK + nonce. */
  uint8_t k_frame[32];
  if (cc->chacha20_ietf_xor(k_frame, enc_key, 32, nonce, cc->prk) != 0)
    return -3;

  /* 2) libsodium's AEAD expects ciphertext||tag concatenated. The wire
   *    format separates them, so reassemble into a scratch buffer. We use
   *    `out` itself: write ct then tag at the end, then decrypt into the
   *    same buffer (libsodium's IETF decrypt allows in-place - input and
   *    output may alias as long as plaintext fits). To keep it simple we
   *    use a small heap buffer for the assembled ct||tag. */
  uint8_t *ct_with_tag = malloc(ct_len + 16);
  if (!ct_with_tag)
    return -4;
  memcpy(ct_with_tag, ct, ct_len);
  memcpy(ct_with_tag + ct_len, tag, 16);

  unsigned long long pt_len = 0;
  int rc = cc->chacha20poly1305_decrypt(out, &pt_len, NULL, ct_with_tag,
                                        ct_len + 16, NULL, 0, nonce, k_frame);
  free(ct_with_tag);
  if (rc != 0)
    return -5; /* auth failed */
  return (int)pt_len;
}

/* ---- audio thread ----
 *
 * The camera sends audio on the same TUTK AV session as video. The SDK
 * demuxes it into a separate FIFO that you drain via avRecvAudioData
 * on its own thread. Audio frames are encrypted with the same
 * ChaCha20-Poly1305 PRK as video, so decrypt_frame() is reused.
 *
 * Empirically (probe run on RM5766, 2026-05): codec=0x8a (G.711 µ-law),
 * 8 kHz mono, 320B plaintext per 40 ms frame — matches one frame per
 * RTSP packet in the standard PCM_MULAW pipeline.
 *
 * Modes:
 *   - VTECH_AUDIO_FIFO=<path>     production: open the path for write,
 *                                 stream decrypted G.711 plaintext to it
 *                                 (forever, alongside the video loop).
 *                                 vtech-bridge.sh wires this to ffmpeg
 *                                 for MPEG-TS muxing into the RTSP feed.
 *   - VTECH_AUDIO_PROBE_SEC=N     diagnostic: run for N seconds logging
 *                                 codec/size/decrypt outcome to stderr.
 *                                 Can be combined with VTECH_AUDIO_FIFO.
 *   - VTECH_DISABLE_AUDIO=1       (handled in wrapper, not here)
 */
typedef struct {
  int av;
  av_recv_audio_fn recv_audio;
  crypto_ctx_t *cc;
  int duration_sec;     /* 0 = forever */
  const char *out_path; /* NULL = no fifo output (probe-only) */
  int log_first_n;      /* log first N frames to stderr (0 = none) */
} audio_thread_ctx_t;

static void *audio_thread_fn(void *arg) {
  audio_thread_ctx_t *ctx = (audio_thread_ctx_t *)arg;
  /* Generous buffers — VTech audio frames are 380B encrypted / 320B
   * plaintext but other codecs (AAC) could be larger. 32K is paranoid-safe. */
  char abuf[32 * 1024];
  char ainfo[64];
  uint8_t pt[32 * 1024];
  unsigned int aidx = 0;
  int got = 0, written = 0, dec_fail = 0, errs = 0, last_err = 0;
  int last_codec = -1, last_size = -1;
  time_t start = time(NULL);
  /* Open the output fifo here (not on main thread) so the main thread can
   * proceed to the video recv loop immediately. ffmpeg reads inputs in
   * order — it won't open the audio fifo for read until it has video data
   * from input #0, which it can't get until the bridge starts writing
   * video. So opening the fifo here, after spawn, breaks the deadlock. */
  FILE *out_fp = NULL;
  if (ctx->out_path) {
    LOG("audio: opening fifo %s for write (blocks until reader connects)",
        ctx->out_path);
    out_fp = fopen(ctx->out_path, "wb");
    if (!out_fp) {
      LOG("audio: fopen(%s) failed — audio thread exiting", ctx->out_path);
      return NULL;
    }
  }
  LOG("=== audio thread START (%s, fifo=%s) ===",
      ctx->duration_sec == 0 ? "forever" : "timed", out_fp ? "open" : "none");
  while (ctx->duration_sec == 0 || time(NULL) - start < ctx->duration_sec) {
    int rc = ctx->recv_audio(ctx->av, abuf, sizeof(abuf), ainfo, sizeof(ainfo),
                             &aidx);
    if (rc < 0) {
      if (rc != last_err) {
        LOG("audio recv err=%d (0x%x)", rc, (unsigned)rc);
        last_err = rc;
      }
      errs++;
      usleep(20 * 1000);
      continue;
    }
    got++;
    /* TUTK FRAMEINFO_t (audio variant): u16 codec, u8 flags, u8 cam_idx,
     * u8 online_num, u8 reserved[3], u32 reserved2, u32 timestamp.
     * VTech RM5766: codec=0x8a G.711µ, flags=0x02 → 8 kHz mono. */
    uint16_t codec = *(uint16_t *)ainfo;
    uint8_t flags = (uint8_t)ainfo[2];
    uint32_t ts = *(uint32_t *)(ainfo + 12);
    int pt_len = -999; /* sentinel: not attempted */
    if (ctx->cc->ready && rc >= 60) {
      pt_len = decrypt_frame(ctx->cc, (uint8_t *)abuf, rc, pt, sizeof(pt));
      if (pt_len < 0)
        dec_fail++;
    }
    /* Production: write plaintext G.711 bytes to the fifo so ffmpeg can
     * pick them up. Skip if decrypt failed or we're in passthrough range. */
    if (pt_len > 0 && out_fp) {
      if (fwrite(pt, 1, pt_len, out_fp) > 0) {
        written++;
        fflush(out_fp);
      }
    }
    if (got <= ctx->log_first_n || codec != last_codec || rc != last_size) {
      char hex[3 * 32 + 1] = {0};
      int show = rc < 32 ? rc : 32;
      for (int i = 0; i < show; i++)
        snprintf(hex + i * 3, 4, "%02x ", (uint8_t)abuf[i]);
      LOG("audio#%d codec=0x%02x flags=0x%02x ts=%u size=%d pt=%d  %s%s", got,
          codec, flags, ts, rc, pt_len, hex, rc > 32 ? "..." : "");
      last_codec = codec;
      last_size = rc;
    }
  }
  LOG("=== audio thread END  got=%d written=%d dec_fail=%d errs=%d ===", got,
      written, dec_fail, errs);
  if (out_fp)
    fclose(out_fp);
  return NULL;
}

/* ---- talk uplink thread (two-way audio) ----
 *
 * Protocol (reverse-engineered from the 2022 Baby Pro app, see
 * memory/project_vtech_talk_re.md and Camera.java ThreadSendAudio):
 *
 *   1. free_ch = IOTC_Session_Get_Free_Channel(sid)
 *   2. avSendIOCtrl(av, 0x350 SPEAKERSTART, {free_ch:4 LE, 0,0,0,0})  on the
 *      EXISTING video AV channel
 *   3. avServStartEx(in) -> returns a NEW serv index for the uplink channel.
 *      in:  size=0x60, session=sid, channel=free_ch, timeout=30,
 *           server_type=0, resend=0, security=1, 8 auth callbacks
 *           (password_auth/token_auth answer with the device password;
 *           NULLs cause AV_ER_DTLS_AUTH_FAIL -20041).
 *      out: size=0x110 (contents unused so far).
 *      On failure: IOTC_Session_Channel_OFF(sid, free_ch) and abort.
 *   4. Loop: read PCM from the mic fifo, encode via libMediaConvert
 *      AUDIO_ENC_*(codec, sampleRate, channels=1, mode=0), push with
 *      avSendAudioData(serv, data, len, SFrameInfo, 16). Uplink audio is
 *      UNENCRYPTED at the app layer (TK_sendAudioData passes encoded bytes
 *      straight through).
 *      SFrameInfo (16B): [0:2] codec LE16, [2]=2, [3]=0, [4:12] zeros,
 *      [12:16] timestamp ms LE32.
 *   5. Teardown: AUDIO_ENC_DeInit, avServStop(serv),
 *      IOTC_Session_Channel_OFF(sid, free_ch); best-effort SPEAKERSTOP
 *      (0x351) with the same 8B payload.
 *
 * Codec IDs (Java enum values == codec ids): AAC=136, G711U=137, G711A=138,
 * ADPCM=139, PCM=140, SPEEX=141, MP3=142, G726=143. App default is SPEEX;
 * the camera may override via IOCtrl 811 (not captured here - configure via
 * VTECH_TALK_CODEC / VTECH_TALK_RATE instead).
 *
 * Control: VTECH_TALK_CTRL=<fifo> - newline commands "start" / "stop".
 *          VTECH_TALK_PCM=<fifo>  - 8 kHz 16-bit mono PCM from the browser.
 */
typedef struct {
  void *libIOTC;
  void *libAV;
  int sid;             /* IOTC session id */
  int av;              /* video AV serv index (target of IOCtrl 0x350) */
  av_send_ioctl_fn send_ioctl;
  const char *ctrl_fifo;
  const char *pcm_fifo;
  int codec;           /* AUDIO_ENC codec id */
  int sample_rate;
  const char *password; /* device password for DTLS auth callbacks */
  volatile int stop;   /* set by main thread on shutdown */
} talk_ctx_t;

/* --- DTLS auth callbacks for avServStartEx (Camera.java av*Fn_implement) ---
 * With security_mode=1 the SDK asks these for credentials during the DTLS
 * handshake; NULL pointers mean "no password" -> AV_ER_DTLS_AUTH_FAIL
 * (-20041) on the camera. The app answers password_auth/token_auth with the
 * device password (mDevPwd) and rejects everything else with 1. */
static const char *g_talk_pwd = "";

static int talk_pwd_auth(const char *uid, char *pwd_out) {
  /* App logic (Camera.java avPasswordAuthFn_implement): empty uid -> empty
   * password, otherwise mDevPwd. The camera dials in with uid="" here. */
  const char *pwd = (uid && uid[0]) ? g_talk_pwd : "";
  LOG("talk: CB password_auth(uid='%s') -> pwd len=%zu", uid ? uid : "(null)",
      strlen(pwd));
  strncpy(pwd_out, pwd, 63);
  pwd_out[63] = '\0';
  return 0;
}
/* All "reject" callbacks return 1 (same as the app impls). */
static int talk_token_request(int u, const char *a, const char *b, char *c) {
  (void)u; (void)a; (void)b; (void)c;
  LOG("talk: CB token_request");
  return 1;
}
static int talk_token_delete(int u, const char *a) {
  (void)u; (void)a;
  LOG("talk: CB token_delete");
  return 1;
}
static void talk_identity_array(int u, void *a, int *n) {
  (void)u; (void)a;
  LOG("talk: CB identity_array");
  if (n) *n = 0;
}
static void talk_ability(int u, char **a) {
  (void)u; (void)a;
  LOG("talk: CB ability");
}
static int talk_change_password(int u, const char *a, const char *b,
                                const char *c, const char *d) {
  (void)u; (void)a; (void)b; (void)c; (void)d;
  LOG("talk: CB change_password");
  return 1;
}
static int talk_json(int u, const char *a, const char *b, char **c) {
  (void)u; (void)a; (void)b; (void)c;
  LOG("talk: CB json");
  return 1;
}

/* Per-codec encoder buffer sizes (AudioProcess.java table). */
static void talk_enc_bufs(int codec, int *in_len, int *out_len) {
  switch (codec) {
  case 139: /* ADPCM */
    *in_len = 640; *out_len = 640; break;
  case 136: /* AAC */
    *in_len = 512; *out_len = 65535; break;
  case 137: /* G711 mu-law */
  case 138: /* G711 A-law */
  case 143: /* G726 */
    *in_len = 320; *out_len = 2048; break;
  default: /* SPEEX (141), PCM (140), MP3 (142), unknown */
    *in_len = 320; *out_len = 65535; break;
  }
}

static void talk_stop(talk_ctx_t *ctx, int free_ch, int serv, void *enc,
                      int have_serv) {
  typedef void (*av_serv_stop_fn)(int);
  typedef int (*iotc_channel_off_fn)(int, int);
  av_serv_stop_fn serv_stop = (av_serv_stop_fn)dlsym(ctx->libAV, "avServStop");
  iotc_channel_off_fn ch_off =
      (iotc_channel_off_fn)dlsym(ctx->libIOTC, "IOTC_Session_Channel_OFF");
  if (enc) {
    void (*enc_deinit)(void *) =
        (void (*)(void *))dlsym(RTLD_DEFAULT, "AUDIO_ENC_DeInit");
    if (enc_deinit)
      enc_deinit(enc);
  }
  if (have_serv && serv_stop) {
    serv_stop(serv);
    LOG("talk: avServStop(%d) done", serv);
  }
  if (ch_off) {
    int r = ch_off(ctx->sid, free_ch);
    LOG("talk: IOTC_Session_Channel_OFF(sid=%d, ch=%d) = %d", ctx->sid,
        free_ch, r);
  }
  /* Best-effort SPEAKERSTOP notification to the camera. */
  char payload[8] = {0};
  *(uint32_t *)payload = (uint32_t)free_ch;
  int r = ctx->send_ioctl(ctx->av, 0x351, payload, 8);
  LOG("talk: avSendIOCtrl(0x351 SPEAKERSTOP, 8B) = %d", r);
  /* Restart downlink audio (counterpart of the AUDIOSTOP sent at talk start). */
  char pay_audio[8] = {0};
  r = ctx->send_ioctl(ctx->av, 0x300, pay_audio, 8);
  LOG("talk: avSendIOCtrl(0x300 AUDIOSTART, 8B) = %d", r);
}

/* listen_first helper: sends SPEAKERSTART after a delay while the talk thread
 * is already blocked inside avServStartEx (mirrors the app's async enqueue). */
typedef struct {
  talk_ctx_t *ctx;
  int ch;
  int delay_ms;
} speaker_args_t;

static void *speaker_start_fn(void *arg) {
  speaker_args_t *a = (speaker_args_t *)arg;
  usleep((useconds_t)a->delay_ms * 1000);
  char payload[8] = {0};
  *(uint32_t *)payload = (uint32_t)a->ch;
  int rc = a->ctx->send_ioctl(a->ctx->av, 0x350, payload, 8);
  LOG("talk: [listen_first] avSendIOCtrl(0x350 SPEAKERSTART, 8B) = %d "
      "(after %d ms)",
      rc, a->delay_ms);
  free(a);
  return NULL;
}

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

static void talk_session(talk_ctx_t *ctx, int cfd) {
  typedef int (*iotc_get_free_channel_fn)(int);
  typedef int (*av_serv_start_ex_fn)(void *, void *);
  typedef int (*av_send_audio_data_fn)(int, void *, int, void *, int);

  iotc_get_free_channel_fn get_free_ch = (iotc_get_free_channel_fn)dlsym(
      ctx->libIOTC, "IOTC_Session_Get_Free_Channel");
  av_serv_start_ex_fn serv_start_ex =
      (av_serv_start_ex_fn)dlsym(ctx->libAV, "avServStartEx");
  av_send_audio_data_fn send_audio =
      (av_send_audio_data_fn)dlsym(ctx->libAV, "avSendAudioData");
  if (!get_free_ch || !serv_start_ex || !send_audio) {
    LOG("talk: missing SDK symbols (free_ch=%p servStartEx=%p sendAudio=%p)",
        (void *)get_free_ch, (void *)serv_start_ex, (void *)send_audio);
    return;
  }

  /* Optional baseline drain (VTECH_TALK_PRE_DRAIN=<sec>): log whatever IOCtrl
   * the camera has queued BEFORE we send SPEAKERSTART, to tell unsolicited
   * notifications apart from real SPEAKERSTART replies. */
  const char *pd = getenv("VTECH_TALK_PRE_DRAIN");
  if (pd && atoi(pd) > 0) {
    LOG("talk: pre-drain %ds of IOCtrl queue:", atoi(pd));
    drain_log_ioctl("PRE queue", atoi(pd) * 20);
  }

  int free_ch = get_free_ch(ctx->sid);
  if (free_ch < 0) {
    LOG("talk: IOTC_Session_Get_Free_Channel = %d - cannot start", free_ch);
    return;
  }
  LOG("talk: free channel = %d", free_ch);

  /* Kasoo half-duplex sequence: query the uplink audio format (0x32a -> 0x32b
   * reply: int@0 channel, int@4 codec, byte@8 sample-rate idx), then AUDIOSTOP
   * (0x301) so the camera stops downlink audio while we talk. talk_stop()
   * restarts it with AUDIOSTART (0x300) after SPEAKERSTOP. */
  {
    char pay_fmt[8] = {0};
    int fmt_rc = ctx->send_ioctl(ctx->av, 0x32a, pay_fmt, 8);
    LOG("talk: avSendIOCtrl(0x32a GETAUDIOOUTFORMAT_REQ, 8B) = %d", fmt_rc);
    int up_codec = -1, up_rate = -1;
    {
      char ibuf[512];
      for (int i = 0; i < 40 && up_codec < 0; i++) {
        uint32_t t = 0;
        int n = ioctlq_pop(&t, ibuf, sizeof(ibuf), 50);
        if (n < 0)
          continue;
        if (t == 0x32b && n >= 12) {
          up_codec = *(int32_t *)(ibuf + 4);
          up_rate = (uint8_t)ibuf[8];
          LOG("talk: 0x32b reply: codec=%d rate_idx=%d", up_codec, up_rate);
        } else {
          LOG("talk: fmt-wait IOCtrl type=0x%x len=%d", t, n);
        }
      }
    }
    if (up_codec < 0)
      LOG("talk: no 0x32b reply - continuing anyway");
    int stop_rc = ctx->send_ioctl(ctx->av, 0x301, (char[8]){0}, 8);
    LOG("talk: avSendIOCtrl(0x301 AUDIOSTOP, 8B) = %d", stop_rc);
  }

  /* Ordering experiment. Default: SPEAKERSTART first, then avServStartEx
   * (what we did before). VTECH_TALK_ORDER=listen_first: start
   * avServStartEx immediately and send SPEAKERSTART from a helper thread
   * after VTECH_TALK_SPEAKER_DELAY_MS (default 100) - this matches the app's
   * effective ordering, where sendIOCtrl is an async enqueue flushed by a
   * separate thread ~50ms after avServStartEx began listening. */
  const char *order = getenv("VTECH_TALK_ORDER");
  int listen_first = order && strcmp(order, "listen_first") == 0;
  int rc = 0;
  if (!listen_first) {
    /* SPEAKERSTART on the existing video channel; payload = free channel. */
    char payload[8] = {0};
    *(uint32_t *)payload = (uint32_t)free_ch;
    rc = ctx->send_ioctl(ctx->av, 0x350, payload, 8);
    LOG("talk: avSendIOCtrl(0x350 SPEAKERSTART, 8B) = %d", rc);

    /* Drain any IOCtrl the camera answers SPEAKERSTART with (~1s). */
    drain_log_ioctl("camera IOCtrl reply", 20);
  }

  /* listen_first: send SPEAKERSTART from a helper thread while this thread
   * blocks inside avServStartEx. */
  if (listen_first) {
    speaker_args_t *sa = malloc(sizeof(*sa));
    if (sa) {
      sa->ctx = ctx;
      sa->ch = free_ch;
      const char *dm = getenv("VTECH_TALK_SPEAKER_DELAY_MS");
      sa->delay_ms = dm ? atoi(dm) : 100;
      pthread_t th;
      if (pthread_create(&th, NULL, speaker_start_fn, sa) == 0) {
        pthread_detach(th);
        LOG("talk: listen_first - SPEAKERSTART(ch=%d) scheduled in %d ms",
            free_ch, sa->delay_ms);
      } else {
        LOG("talk: listen_first - pthread_create failed, fallback order");
        char payload[8] = {0};
        *(uint32_t *)payload = (uint32_t)free_ch;
        rc = ctx->send_ioctl(ctx->av, 0x350, payload, 8);
        LOG("talk: avSendIOCtrl(0x350 SPEAKERSTART, 8B) = %d", rc);
        free(sa);
      }
    } else {
      LOG("talk: listen_first - OOM, fallback order");
      char payload[8] = {0};
      *(uint32_t *)payload = (uint32_t)free_ch;
      rc = ctx->send_ioctl(ctx->av, 0x350, payload, 8);
      LOG("talk: avSendIOCtrl(0x350 SPEAKERSTART, 8B) = %d", rc);
    }
  }

  /* avServStartEx - in-struct layout validated against libAVAPIs disasm:
   * size>=0x60, channel byte <=0x1f, out->size >=0x110, else -20000. */
  typedef struct {
    uint32_t size;      /* 0x00 = 0x60 */
    uint32_t session;   /* 0x04 */
    uint8_t channel;    /* 0x08 */
    uint8_t _pad[3];
    uint32_t timeout;   /* 0x0c sec */
    uint32_t server_type; /* 0x10 = 0 */
    uint32_t resend;    /* 0x14 = 0 */
    uint32_t security;  /* 0x18 = 1 (SECURITY_MODE) */
    /* 0x20..0x58 callback order == St_AVServStartInConfig.java fields:
     * password_auth, token_auth, token_request, token_delete,
     * identity_array_request, ability_request, change_password_request,
     * json_request. NULLs -> DTLS AUTH_FAIL (-20041) on this camera. */
    void *cb[8];
  } TalkServStartIn;
  TalkServStartIn cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.size = 0x60;
  cfg.session = (uint32_t)ctx->sid;
  cfg.channel = (uint8_t)free_ch;
  cfg.timeout = 30;
  cfg.server_type = 0;
  cfg.resend = 0;
  cfg.security = 1;
  g_talk_pwd = ctx->password ? ctx->password : "";
  int noauth = getenv("VTECH_TALK_NOAUTH") && atoi(getenv("VTECH_TALK_NOAUTH"));
  if (noauth) {
    LOG("talk: VTECH_TALK_NOAUTH=1 - NULL callbacks");
  } else {
    cfg.cb[0] = (void *)talk_pwd_auth;
    cfg.cb[1] = (void *)talk_pwd_auth;
    cfg.cb[2] = (void *)talk_token_request;
    cfg.cb[3] = (void *)talk_token_delete;
    cfg.cb[4] = (void *)talk_identity_array;
    cfg.cb[5] = (void *)talk_ability;
    cfg.cb[6] = (void *)talk_change_password;
    cfg.cb[7] = (void *)talk_json;
  }
  uint8_t sout[0x110];
  memset(sout, 0, sizeof(sout));
  *(uint32_t *)sout = 0x110;
  struct timespec ts0, ts1;
  clock_gettime(CLOCK_MONOTONIC, &ts0);
  int serv = serv_start_ex(&cfg, sout);
  clock_gettime(CLOCK_MONOTONIC, &ts1);
  LOG("talk: avServStartEx(ch=%d) = %d after %d ms", free_ch, serv,
      (int)((ts1.tv_sec - ts0.tv_sec) * 1000 +
            (ts1.tv_nsec - ts0.tv_nsec) / 1000000));

  /* Drain IOCtrl replies that arrived while we were blocked (~1s). */
  drain_log_ioctl("post IOCtrl", 20);
  if (serv < 0) {
    LOG("talk: serv start failed - releasing channel %d", free_ch);
    talk_stop(ctx, free_ch, -1, NULL, 0);
    return;
  }

  /* App sends a SECOND SPEAKERSTART on the video channel once the serv
   * channel is up (ThreadSendAudio: opcode 0x350, payload = serv channel
   * idx) - this is the "AV stream go" trigger for the speaker path. */
  {
    uint8_t payload[8] = {0};
    *(uint32_t *)payload = (uint32_t)serv;
    int rc = ctx->send_ioctl(ctx->av, 0x350, (const char *)payload, 8);
    LOG("talk: avSendIOCtrl(0x350 SPEAKERSTART stream-go serv=%d) = %d",
        serv, rc);
  }

  /* Encoder handle from libMediaConvert.so (already dlopen'd RTLD_GLOBAL by
   * main; fall back to explicit dlopen if needed). */
  void *(*enc_init)(int, int, int, int) =
      (void *(*)(int, int, int, int))dlsym(RTLD_DEFAULT, "AUDIO_ENC_Init");
  int (*enc_encode)(void *, uint8_t *, int, uint8_t *) =
      (int (*)(void *, uint8_t *, int, uint8_t *))dlsym(
          RTLD_DEFAULT, "AUDIO_ENC_Encode");
  if (!enc_init || !enc_encode) {
    void *libmc = dlopen("/data/local/tmp/libMediaConvert.so",
                         RTLD_NOW | RTLD_GLOBAL);
    if (libmc) {
      enc_init = (void *(*)(int, int, int, int))dlsym(libmc, "AUDIO_ENC_Init");
      enc_encode = (int (*)(void *, uint8_t *, int, uint8_t *))dlsym(
          libmc, "AUDIO_ENC_Encode");
    }
  }
  if (!enc_init || !enc_encode) {
    LOG("talk: AUDIO_ENC_* not found - cannot encode");
    talk_stop(ctx, free_ch, serv, NULL, 1);
    return;
  }
  void *enc = enc_init(ctx->codec, ctx->sample_rate, 1, 0);
  if (!enc) {
    LOG("talk: AUDIO_ENC_Init(codec=%d, rate=%d) failed", ctx->codec,
        ctx->sample_rate);
    talk_stop(ctx, free_ch, serv, NULL, 1);
    return;
  }
  LOG("talk: encoder up (codec=%d rate=%d ch=1 mode=0)", ctx->codec,
      ctx->sample_rate);

  /* Mic PCM fifo - O_RDWR so this process counts as a writer and the fifo
   * never reports EOF between chunks: the browser POSTs every chunk as a
   * separate open/write/close, and a read-side EOF would end the session
   * after the first chunk. The session ends on "stop" or ctx->stop only. */
  int pdfd = open(ctx->pcm_fifo, O_RDWR);
  if (pdfd < 0) {
    LOG("talk: open pcm fifo %s: %s", ctx->pcm_fifo, strerror(errno));
    talk_stop(ctx, free_ch, serv, enc, 1);
    return;
  }

  int in_len, out_len;
  talk_enc_bufs(ctx->codec, &in_len, &out_len);
  uint8_t *pcm = malloc(in_len);
  uint8_t *outbuf = malloc(out_len);
  if (!pcm || !outbuf) {
    free(pcm);
    free(outbuf);
    if (pdfd >= 0)
      close(pdfd);
    talk_stop(ctx, free_ch, serv, enc, 1);
    return;
  }

  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  long frames_sent = 0, enc_fail = 0, send_fail = 0, last_send_err = 0;
  LOG("talk: === streaming (in=%dB/frame) ===", in_len);
  int running = 1;
  while (running && !ctx->stop) {
    /* Poll both fifos: PCM frames drive the stream, ctrl carries "stop"
     * (and is checked even while PCM is silent). */
    struct pollfd pfds[2];
    pfds[0].fd = pdfd;
    pfds[0].events = POLLIN;
    pfds[1].fd = cfd;
    pfds[1].events = POLLIN;
    int pr = poll(pfds, 2, 100);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (pr > 0 && (pfds[1].revents & POLLIN)) {
      char cbuf[64];
      ssize_t n = read(cfd, cbuf, sizeof(cbuf) - 1);
      if (n > 0) {
        cbuf[n] = '\0';
        while (n > 0 && (cbuf[n - 1] == '\n' || cbuf[n - 1] == '\r'))
          cbuf[--n] = '\0';
        if (handle_setting_cmd(ctx, cbuf)) {
          /* settings command consumed (before the 'stop' substring check:
           * "lullabystop" contains "stop") */
        } else if (strstr(cbuf, "stop")) {
          LOG("talk: ctrl 'stop' received");
          running = 0;
          break;
        }
      }
      /* n == 0 (ctrl EOF): keep streaming until pcm EOF or shutdown. */
    }
    if (!running)
      break;
    if (pr == 0 || !(pfds[0].revents & POLLIN))
      continue; /* nothing to encode yet */
    /* Read exactly in_len bytes (fifo reads may be partial). */
    int got = 0;
    while (got < in_len && running) {
      ssize_t n = read(pdfd, pcm + got, in_len - got);
      if (n > 0) {
        got += (int)n;
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0) {
        LOG("talk: pcm read err: %s", strerror(errno));
        break;
      }
      LOG("talk: pcm fifo EOF after %ld frames", frames_sent);
      running = 0;
      break;
    }
    if (!running)
      break;

    int n = enc_encode(enc, pcm, in_len, outbuf);
    if (n <= 0) {
      enc_fail++;
      if (enc_fail <= 5)
        LOG("talk: encode failed rc=%d", n);
      continue;
    }
    /* SFrameInfo: 16B, see header comment. */
    uint8_t fi[16];
    memset(fi, 0, sizeof(fi));
    *(uint16_t *)fi = (uint16_t)ctx->codec;
    fi[2] = 2;
    /* App uses wall-clock ms (System.currentTimeMillis()). */
    struct timespec tn;
    clock_gettime(CLOCK_REALTIME, &tn);
    uint32_t ts_ms = (uint32_t)tn.tv_sec * 1000u +
                     (uint32_t)(tn.tv_nsec / 1000000);
    *(uint32_t *)(fi + 12) = ts_ms;
    int sr = send_audio(serv, outbuf, n, fi, 16);
    if (sr < 0) {
      send_fail++;
      if (sr != last_send_err) {
        LOG("talk: avSendAudioData err=%d (0x%x)", sr, (unsigned)sr);
        last_send_err = sr;
      }
    } else {
      frames_sent++;
      if (frames_sent <= 3 || frames_sent % 250 == 0)
        LOG("talk: sent frame #%ld (%dB enc)", frames_sent, n);
    }
  }
  close(pdfd);
  free(pcm);
  free(outbuf);
  talk_stop(ctx, free_ch, serv, enc, 1);
  LOG("talk: === stopped (frames=%ld enc_fail=%ld send_fail=%ld) ===",
      frames_sent, enc_fail, send_fail);
}

static void *talk_thread_fn(void *arg) {
  talk_ctx_t *ctx = (talk_ctx_t *)arg;
  LOG("talk: thread START (ctrl=%s pcm=%s codec=%d rate=%d)", ctx->ctrl_fifo,
      ctx->pcm_fifo, ctx->codec, ctx->sample_rate);

  /* O_RDWR: the relay opens/writes/closes the fifo per command, so a
   * read-only fd sees EOF after the first command and the thread (with it
   * the whole bridge stream) dies. With O_RDWR this process is itself a
   * writer, so the fifo never reports EOF. */
  int cfd = open(ctx->ctrl_fifo, O_RDWR | O_NONBLOCK);
  if (cfd < 0) {
    LOG("talk: open ctrl fifo %s: %s", ctx->ctrl_fifo, strerror(errno));
    return NULL;
  }
  char cmd[64];
  size_t cmd_len = 0;
  int running = 0;
  while (!ctx->stop) {
    struct pollfd pfd = {cfd, POLLIN, 0};
    int pr = poll(&pfd, 1, 200);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (pr > 0) {
      ssize_t n = read(cfd, cmd + cmd_len, sizeof(cmd) - 1 - cmd_len);
      if (n > 0) {
        cmd_len += (size_t)n;
        cmd[cmd_len] = '\0';
        /* Process complete newline-terminated commands. */
        char *nl;
        while ((nl = strchr(cmd, '\n')) != NULL) {
          *nl = '\0';
          char *line = cmd;
          while (*line == ' ' || *line == '\r' || *line == '\t')
            line++;
          if (strcmp(line, "start") == 0 && !running) {
            running = 1;
            talk_session(ctx, cfd);
            running = 0;
          } else if (strcmp(line, "stop") == 0) {
            /* Handled inside talk_session; here only relevant if idle. */
          } else if (!handle_setting_cmd(ctx, line)) {
            LOG("talk: ctrl: unknown command '%s'", line);
          }
          memmove(cmd, nl + 1, strlen(nl + 1) + 1);
          cmd_len = strlen(cmd);
        }
      } else if (n == 0) {
        /* Ctrl writer closed - nothing more to command. Exit. */
        LOG("talk: ctrl fifo EOF - thread exiting");
        break;
      }
    }
  }
  close(cfd);
  LOG("talk: thread END");
  return NULL;
}

int vtech_bridge_run(const char *uid, const char *password, int duration) {
  /* The frame loop writes H.264 to stdout, which go2rtc reads. If that pipe
   * ever closes before go2rtc kills us explicitly, the default SIGPIPE would
   * terminate the process silently - ignore it so writes just fail with
   * EPIPE and the normal shutdown path stays in control. */
  signal(SIGPIPE, SIG_IGN);

  if (!uid || !*uid || !password || !*password || duration < 0) {
    fprintf(stderr, "[bridge] FATAL: invalid stream configuration\n");
    return 1;
  }

  const char *license_path = getenv("VTECH_LICENSE_KEY_FILE");
  if (!license_path || !*license_path) {
    fprintf(stderr,
            "[bridge] FATAL: VTECH_LICENSE_KEY_FILE env var not set.\n"
            "Supply a key you are lawfully authorized to use.\n");
    return 1;
  }
  char *license_key = load_license_key(license_path);
  if (!license_key) {
    fprintf(stderr, "[bridge] FATAL: could not read license key from '%s'\n",
            license_path);
    return 1;
  }

  /* Load libs in dependency order. */
  /* libdnsfix.so (optional) - bionic-resolver-redirector for chroot
   * environments. Loaded first with RTLD_GLOBAL so its connect() override
   * is visible to subsequently-loaded TUTK libs. Silently ignored if
   * absent (no-op on a real Android phone). */
  {
    void *h = dlopen("/data/local/tmp/libdnsfix.so", RTLD_NOW | RTLD_GLOBAL);
    if (h)
      LOG("dlopen ok: /data/local/tmp/libdnsfix.so (chroot DNS shim active)");
  }

  void *libGlobal = xdlopen("/data/local/tmp/libTUTKGlobalAPIs.so");
  void *libIOTC = xdlopen("/data/local/tmp/libIOTCAPIs.so");
  /* Older (VM901-era) TUTK SDK splits sCHL into its own lib. dlopen it if
   * present so its symbols resolve; harmless if missing. */
  void *libSCHL = dlopen("/data/local/tmp/libsCHL.so", RTLD_NOW | RTLD_GLOBAL);
  if (libSCHL)
    LOG("dlopen ok: /data/local/tmp/libsCHL.so");
  void *libAV = xdlopen("/data/local/tmp/libAVAPIs.so");
  void *libSodium = xdlopen("/data/local/tmp/libsodium.so");

  /* Resolve SDK symbols */
  set_license_fn set_license =
      (set_license_fn)xdlsym(libGlobal, "TUTK_SDK_Set_License_Key");
  iotc_init_fn iotc_init = (iotc_init_fn)xdlsym(libIOTC, "IOTC_Initialize2");
  /* sCHL init: prefer libIOTCAPIs, fall back to libsCHL.so (older SDK),
   * and if neither exports it, skip — the bridge runs security_mode=0
   * (plain) anyway because the crypto happens at the app layer. */
  iotc_schl_init_fn schl_init =
      (iotc_schl_init_fn)dlsym(libIOTC, "IOTC_sCHL_initialize");
  if (!schl_init && libSCHL)
    schl_init = (iotc_schl_init_fn)dlsym(libSCHL, "IOTC_sCHL_initialize");
  /* App never calls IOTC_sCHL_initialize explicitly (avInitialize handles
   * DTLS internally). A double init may corrupt the sCHL state -> -20006.
   * VTECH_SCHL_INIT=1 to force. */
  if (!getenv("VTECH_SCHL_INIT") || atoi(getenv("VTECH_SCHL_INIT")) == 0)
    schl_init = NULL;
  av_init_fn av_init = (av_init_fn)xdlsym(libAV, "avInitialize");
  iotc_get_sid_fn get_sid =
      (iotc_get_sid_fn)xdlsym(libIOTC, "IOTC_Get_SessionID");
  iotc_connect_fn iotc_connect =
      (iotc_connect_fn)dlsym(libIOTC, getenv("VTECH_CONNECT_FN")
                                     ? getenv("VTECH_CONNECT_FN")
                                     : "IOTC_Connect_ByUID_Parallel");
  if (!iotc_connect)
    DIE("connect fn not found");
  av_client_start_ex_fn av_start_ex =
      (av_client_start_ex_fn)xdlsym(libAV, "avClientStartEx");
  av_send_ioctl_fn send_ioctl = (av_send_ioctl_fn)xdlsym(libAV, "avSendIOCtrl");
  av_recv_ioctl_fn recv_ioctl = (av_recv_ioctl_fn)xdlsym(libAV, "avRecvIOCtrl");
  av_recv_frame2_fn recv_frame =
      (av_recv_frame2_fn)xdlsym(libAV, "avRecvFrameData2");

  /* Resolve libsodium symbols */
  sodium_init_fn sodium_init = (sodium_init_fn)xdlsym(libSodium, "sodium_init");
  crypto_kx_keypair_fn kx_keypair =
      (crypto_kx_keypair_fn)xdlsym(libSodium, "crypto_kx_keypair");
  crypto_scalarmult_fn scalarmult =
      (crypto_scalarmult_fn)xdlsym(libSodium, "crypto_scalarmult");
  crypto_auth_hmacsha256_fn hmac256 =
      (crypto_auth_hmacsha256_fn)xdlsym(libSodium, "crypto_auth_hmacsha256");
  crypto_ctx_t cc = {0};
  cc.chacha20_ietf_xor = (crypto_stream_chacha20_ietf_xor_fn)xdlsym(
      libSodium, "crypto_stream_chacha20_ietf_xor");
  cc.chacha20poly1305_decrypt =
      (crypto_aead_chacha20poly1305_ietf_decrypt_fn)xdlsym(
          libSodium, "crypto_aead_chacha20poly1305_ietf_decrypt");

  int rc;

  /* 1) License */
  rc = set_license(license_key);
  LOG("TUTK_SDK_Set_License_Key = %d", rc);
  if (rc < 0)
    DIE("license rejected");

  /* 2) sodium_init (mandatory before any libsodium primitive on some platforms)
   */
  rc = sodium_init();
  LOG("sodium_init = %d", rc);
  if (rc < 0)
    DIE("sodium_init failed");

  /* 3) Initialise IOTC + AV + DTLS */
  /* App uses a random UDP port in [10000,20000); port 0 behaves
   * differently in some SDK builds. */
  {
    typedef int (*set_region_fn)(int);
    set_region_fn set_region =
        (set_region_fn)xdlsym(libGlobal, "TUTK_SDK_Set_Region");
    int region = getenv("VTECH_TUTK_REGION") ? atoi(getenv("VTECH_TUTK_REGION")) : 2;
    if (region > 0)
      LOG("TUTK_SDK_Set_Region(%d) = %d", region, set_region(region));
  }
  uint32_t iotc_port = getenv("VTECH_IOTC_PORT")
                           ? (uint32_t)atoi(getenv("VTECH_IOTC_PORT"))
                           : (uint32_t)((time(NULL) % 10000) + 10000);
  rc = iotc_init(iotc_port);
  LOG("IOTC_Initialize2(port=%u) = %d", iotc_port, rc);
  if (rc < 0)
    DIE("IOTC_Initialize2 failed");

  rc = av_init(16);
  LOG("avInitialize = %d", rc);
  if (rc < 0)
    DIE("avInitialize failed");

  /* Vendor SDK logs may contain device/session identifiers. Keep them off
   * unless explicitly enabled for an isolated diagnostic run. */
  const char *debug_sdk = getenv("VTECH_DEBUG_SDK");
  if (debug_sdk && strcmp(debug_sdk, "1") == 0) {
    typedef void (*set_log_path_fn)(char *, int);
    set_log_path_fn set_log_path =
        (set_log_path_fn)dlsym(libIOTC, "IOTC_Set_Log_Path");
    if (set_log_path) {
      set_log_path("/data/local/tmp/iotc_sdk.log", 4);
      LOG("IOTC_Set_Log_Path set");
    }
    typedef void (*av_log_path_fn)(char *, int);
    av_log_path_fn av_log = (av_log_path_fn)dlsym(libAV, "AV_Set_Log_Path");
    if (av_log) {
      av_log("/data/local/tmp/av_sdk.log", 4);
      LOG("AV_Set_Log_Path set");
    }
  }

  if (schl_init) {
    rc = schl_init();
    LOG("IOTC_sCHL_initialize = %d", rc);
    if (rc < 0)
      DIE("IOTC_sCHL_initialize failed");
  } else {
    LOG("IOTC_sCHL_initialize not available in this SDK — skipped");
  }

  /* 4) Get a session slot + connect.
   *
   * Before the connect we do an `IOTC_Lan_Search` broadcast on the
   * local subnet. This is what discovers the camera over UDP without
   * needing TUTK's cloud master server to track the camera's current
   * IP. The side-effect we care about is that the SDK populates its
   * internal device cache from the broadcast replies, so the
   * subsequent `IOTC_Connect_ByUID_Parallel` call uses the LAN-direct
   * path immediately instead of waiting on (and being misled by) the
   * cloud master's stale "device not listening" response. This makes
   * the bridge work on isolated networks where the camera has no
   * internet — just LAN reachability between Pi and camera.
   *
   * stLanSearchInfo layout (from TUTK SDK 4.x headers): UID[24] +
   * IP[16] + Port:u16 + DeviceName[64] + Reserved[64] = 168 bytes per
   * entry. We allocate generously (8 entries × 256 B) to be tolerant
   * of small per-version layout drift.
   *
   * VTECH_LAN_SEARCH_MS env var lets you tune the broadcast wait
   * window; default 3s is fine for most networks. Set to 0 to skip
   * Lan_Search entirely (pre-fix behavior — useful for debugging).
   *
   * Port: TUTK changed the default LAN-search broadcast port from
   * 32761 (older SDK) to 32762 (newer SDK). This camera's firmware
   * listens on 32762 — confirmed by pcap of the official app. The
   * SDK we're loading defaults to 32761, so we explicitly set it
   * via IOTC_Set_LanSearchPort before the search. Override with
   * VTECH_LAN_SEARCH_PORT if you need a different port. */
  typedef int (*set_lan_port_fn)(unsigned short);
  set_lan_port_fn set_lan_port =
      (set_lan_port_fn)dlsym(libIOTC, "IOTC_Set_LanSearchPort");
  unsigned short lan_port =
      getenv("VTECH_LAN_SEARCH_PORT")
          ? (unsigned short)atoi(getenv("VTECH_LAN_SEARCH_PORT"))
          : 32762;
  if (set_lan_port) {
    int rc_port = set_lan_port(lan_port);
    LOG("IOTC_Set_LanSearchPort(%u) = %d", lan_port, rc_port);
  } else {
    LOG("IOTC_Set_LanSearchPort not in libIOTCAPIs.so — using SDK default "
        "port");
  }

  typedef int (*lan_search_fn)(void *, int, int);
  lan_search_fn lan_search = (lan_search_fn)dlsym(libIOTC, "IOTC_Lan_Search");
  int lan_ms = getenv("VTECH_LAN_SEARCH_MS")
                   ? atoi(getenv("VTECH_LAN_SEARCH_MS"))
                   : 3000;
  if (lan_search && lan_ms > 0) {
    char results[8 * 256] = {0};
    int found = lan_search(results, 8, lan_ms);
    LOG("IOTC_Lan_Search = %d device(s) on LAN (%dms scan)", found, lan_ms);
    /* Identifier logging is opt-in because a camera UID is a credential-like
     * device identifier. IP addresses remain useful for local diagnostics. */
    for (int i = 0; i < found && i < 8; i++) {
      const char *entry = results + i * 168;
      char uid_buf[21] = {0};
      char ip_buf[17] = {0};
      memcpy(uid_buf, entry, 20);
      memcpy(ip_buf, entry + 24, 16);
      const char *log_ids = getenv("VTECH_DEBUG_IDENTIFIERS");
      if (log_ids && strcmp(log_ids, "1") == 0)
        LOG("  [%d] UID=%s IP=%s", i, uid_buf, ip_buf);
      else
        LOG("  [%d] device identifier=<redacted> IP=%s", i, ip_buf);
    }
  } else if (!lan_search) {
    LOG("IOTC_Lan_Search not in libIOTCAPIs.so — skipping LAN scan");
  } else {
    LOG("IOTC_Lan_Search skipped (VTECH_LAN_SEARCH_MS=0)");
  }

  int sid = get_sid();
  LOG("IOTC_Get_SessionID = %d", sid);

  int session;
  const char *authkey = getenv("VTECH_AUTHKEY");
  if (authkey && *authkey) {
    /* VTech VM901 path: camera rejects auth-less connects with -68
     * (IOTC_ER_DEVICE_REJECT_BY_WRONG_AUTH_KEY). The official app uses
     * IOTC_Connect_ByUIDEx with an 8-char authKey (captured live). */
    typedef struct {
      int structSize;           /* 0x98 = 152 */
      int authenticationType;   /* 0 */
      char authKey[8];
      char deviceRegion[132];
      int timeout;              /* 10 */
    } IOTCConnectInput;
    /* Legacy (2022) TUTK SDK expects a 20-byte struct (structSize 0x14,
     * authenticationType 0, inline authKey[12]) and answers
     * IOTC_ER_INVALID_ARG (-46) on any other structSize. Newer SDKs use
     * the 0x98 layout above. Try the new layout first, retry with the
     * legacy one on -46 (validation-only rejection). */
    typedef struct {
      int structSize;         /* 0x14 = 20 */
      int authenticationType; /* 0 */
      char authKey[12];
    } IOTCConnectInputLegacy;
    typedef int (*iotc_connect_ex_fn)(const char *, int, IOTCConnectInput *);
    iotc_connect_ex_fn connect_ex =
        (iotc_connect_ex_fn)dlsym(libIOTC, "IOTC_Connect_ByUIDEx");
    if (!connect_ex)
      DIE("IOTC_Connect_ByUIDEx not found");
    IOTCConnectInput in = {0};
    in.structSize = 0x98;
    in.authenticationType = getenv("VTECH_AUTHTYPE") ? atoi(getenv("VTECH_AUTHTYPE")) : 0;
    memset(in.authKey, 0, sizeof(in.authKey));
    memcpy(in.authKey, authkey, strlen(authkey) > 8 ? 8 : strlen(authkey));
    const char *region = getenv("VTECH_REGION");
    if (region && *region) {
      size_t rl = strlen(region);
      memcpy(in.deviceRegion, region, rl > 131 ? 131 : rl);
    }
    in.timeout = getenv("VTECH_TIMEOUT") ? atoi(getenv("VTECH_TIMEOUT")) : 10;
    session = connect_ex(uid, sid, &in);
    LOG("IOTC_Connect_ByUIDEx(size=0x98, region=%.10s) = %d", in.deviceRegion, session);
    if (session == -46) {
      IOTCConnectInputLegacy lin = {0};
      lin.structSize = 0x14;
      lin.authenticationType = 0;
      memcpy(lin.authKey, authkey, strlen(authkey) > 11 ? 11 : strlen(authkey));
      session = connect_ex(uid, sid, (IOTCConnectInput *)&lin);
      LOG("IOTC_Connect_ByUIDEx(size=0x14, legacy) = %d", session);
    }
  } else {
    session = iotc_connect(uid, sid);
    LOG("IOTC_Connect_ByUID_Parallel = %d", session);
  }
  if (session < 0)
    DIE("connect failed");

  /* Raw session diagnostics can expose identifiers and network metadata. */
  if (debug_sdk && strcmp(debug_sdk, "1") == 0) {
    typedef int (*iotc_session_check_fn)(int, void *);
    iotc_session_check_fn sess_check =
        (iotc_session_check_fn)dlsym(libIOTC, "IOTC_Session_Check");
    if (sess_check) {
      unsigned char sinfo[256];
      memset(sinfo, 0, sizeof(sinfo));
      int sc = sess_check(session, sinfo);
      LOG("IOTC_Session_Check = %d", sc);
      for (int i = 0; i < 128; i += 16) {
        char hex[64] = {0}, asc[24] = {0};
        for (int j = 0; j < 16; j++) {
          snprintf(hex + j * 3, 4, "%02x ", sinfo[i + j]);
          asc[j] = (sinfo[i + j] >= 32 && sinfo[i + j] < 127) ? sinfo[i + j] : '.';
        }
        LOG("  sinfo[%3d]: %s %s", i, hex, asc);
      }
    }
  }

  /* 5) avClientStartEx (plain mode - camera firmware too old for SDK DTLS).
   * Real video unlock comes from the X25519 / ChaCha20-Poly1305 handshake
   * we drive at the application layer via IOCtrl 0x820/0x821 below. */
  AvClientStartInArgs in = {0};
  AvClientStartOutArgs out = {0};
  /* Channel ID + account string are env-overridable for empirical testing
   * (some cameras gate HD by channel or account string). */
  int channel_id =
      getenv("VTECH_IOTC_CHANNEL") ? atoi(getenv("VTECH_IOTC_CHANNEL")) : 0;
  const char *account =
      getenv("VTECH_ACCOUNT") ? getenv("VTECH_ACCOUNT") : "admin";

  in.size = sizeof(in);
  in.iotc_session_id = (uint32_t)session;
  in.iotc_channel_id = (uint8_t)channel_id;
  in.timeout_sec = getenv("VTECH_AV_TMO") ? atoi(getenv("VTECH_AV_TMO")) : 30;
  in.account_or_identity = (char *)account;
  in.password_or_token = (char *)password;
  in.resend = getenv("VTECH_RESEND") ? atoi(getenv("VTECH_RESEND")) : 1;
  /* App capture: security_mode=1 (SDK-level DTLS via sCHL) is required by
   * VM901 firmware; plain mode gets AV_ER_-20011. */
  in.security_mode = getenv("VTECH_SEC_MODE") ? atoi(getenv("VTECH_SEC_MODE")) : 1;
  in.auth_type = 0;     /* password */
  in.sync_recv_data = 0;
  in.dtls_cipher_suites = NULL;
  out.size = sizeof(out);
  /* Differential attempts vs the app (which succeeds):
   * - region EU before init would be ideal but region is global; try here
   *   anyway via TUTKGlobalAPIs if not already set.
   * - avClientSetMaxBufSize: the camera's DTLS flight may exceed the
   *   default AV buffer -> AV_ER_EXCEED_MAX_SIZE (-20006). */
  {
    typedef void (*av_maxbuf_fn)(int);
    av_maxbuf_fn set_maxbuf = (av_maxbuf_fn)dlsym(libAV, "avClientSetMaxBufSize");
    int maxbuf = getenv("VTECH_AV_MAXBUF") ? atoi(getenv("VTECH_AV_MAXBUF")) : 2097152;
    if (set_maxbuf && maxbuf > 0) {
      set_maxbuf(maxbuf);
      LOG("avClientSetMaxBufSize(%d) done", maxbuf);
    }
  }
  int av = av_start_ex(&in, &out);
  LOG("avClientStartEx = %d  serv=%u resend=%u sec=%u 2way=%u", av,
      out.server_type, out.resend, out.security_mode, out.two_way_streaming);
  if (av < 0)
    DIE("avClientStartEx failed");

  /* --- HD-path channel-state probe (diagnostic) ---
   *
   * Logs the libAVAPIs channel-struct flags for diagnostic purposes.
   * Useful for future protocol RE; harmless in production.
   * Channel located via session table at libAVAPIs static offset
   * 0x4d1c0 → +sid*0xa0 → +0x98 (per FUN_00117aa8 in the unstripped
   * TUTK SDK build). See memory/project_vtech_hd_investigation.md. */
  {
    uint8_t *libav_base = find_lib_base("libAVAPIs");
    uint8_t *channel = NULL;
    if (libav_base) {
      uint8_t *session_table = *(uint8_t **)(libav_base + 0x4d1c0);
      if (session_table)
        channel = *(uint8_t **)(session_table + (long)av * 0xa0 + 0x98);
    }
    if (channel) {
      LOG("channel-probe: %p +0x90=%u +0xe8=0x%x +0x1f80=%u +0x1f84=%u "
          "+0x1908=%u",
          channel, *(uint8_t *)(channel + 0x90), *(uint32_t *)(channel + 0xe8),
          *(uint32_t *)(channel + 0x1f80), *(uint32_t *)(channel + 0x1f84),
          *(uint8_t *)(channel + 0x1908));
    }
  }

  /* 6) Pre-handshake IOCtrls - match the official app's order:
   *     0xff (4B zeros) - pre-init / new-session marker
   *     0x330 DEVINFO_REQ (20B) - request device info
   *     (Note: 0x1ff IPCAM_START is sent AFTER the handshake, NOT here.
   *      Sending it before auth puts the camera in low-rate snapshot
   *      mode for our session.) */
  char z4[4] = {0};
  char devinfo_req[20] = {0, 1, 0x12, 0x34};
  for (int i = 4; i < 20; i++)
    devinfo_req[i] = (char)(rand() & 0xff);

  rc = send_ioctl(av, 0xff, z4, 4);
  LOG("avSendIOCtrl(0x0ff PRE_INIT, 4B) = %d", rc);
  usleep(50 * 1000);

  rc = send_ioctl(av, 0x330, devinfo_req, 20);
  LOG("avSendIOCtrl(0x330 DEVINFO_REQ, 20B) = %d", rc);
  usleep(50 * 1000);

  /* 0x320 SETSTREAMCTRL was a red herring - the official app doesn't
   * send it and sending it during our session locks us to low-rate
   * snapshot mode. Removed. */

  /* 7) Crypto handshake.
   *
   * Generate an ephemeral X25519 keypair, send our public key in IOCtrl 0x820
   * (payload = [counter:4 LE][my_pub:32]), wait for IOCtrl 0x821 with the
   * camera's pubkey + 32B salt, then derive the per-session PRK.
   *
   *   Outbound:  IOCtrl 0x820  payload [counter:4 LE][my_pub:32]            (36
   * B) Inbound:   IOCtrl 0x821  payload [status:4][valid:4][?:4]
   *                                    [cam_pub:32][cam_salt:32] (≥76 B)
   *
   *   shared = X25519(my_priv, cam_pub)
   *   PRK    = HMAC-SHA256(key=cam_salt, data=shared)            //
   * HKDF-Extract
   *
   * Per-frame:  K_frame = ChaCha20-IETF-XOR(enc_key, nonce, key=PRK)
   *             plaintext = ChaCha20-Poly1305-IETF(ciphertext+tag, nonce,
   * K_frame)
   */
  uint8_t my_pub[32], my_priv[32];
  if (kx_keypair(my_pub, my_priv) != 0)
    DIE("crypto_kx_keypair failed");
  hexlog("my_pub", my_pub, 32);

  uint8_t hs_req[36];
  uint32_t counter = 1;
  memcpy(hs_req, &counter, 4); /* little-endian on aarch64 */
  memcpy(hs_req + 4, my_pub, 32);

  rc = send_ioctl(av, 0x820, (char *)hs_req, 36);
  LOG("avSendIOCtrl(0x820 HANDSHAKE_REQ, 36B) = %d", rc);

  /* Drain incoming IOCtrls until we see 0x821 (or timeout after ~3 seconds). */
  char ioctl_buf[1024];
  uint32_t got_type = 0;
  int got_len = 0;
  int hs_ok = 0;
  for (int attempt = 0; attempt < 60; attempt++) {
    got_type = 0;
    rc = recv_ioctl(av, &got_type, ioctl_buf, sizeof(ioctl_buf), 50 /*ms*/);
    if (rc < 0)
      continue; /* timeout/empty - keep polling */
    LOG("avRecvIOCtrl: type=0x%x len=%d", got_type, rc);
    if (got_type == 0x821) {
      got_len = rc;
      hs_ok = 1;
      break;
    }
  }
  if (!hs_ok)
    DIE("did not receive IOCtrl 0x821 within ~3s");
  if (got_len < 76)
    DIE("0x821 too short (%d bytes, need >=76)", got_len);

  /* Layout per MultiViewActivity$66.smali :sswitch_14d:
   *   v3 = 0, v8 = 4
   *   v4 = byteArrayToInt_Little(v0, 0)  -> must equal 0
   *   v5 = byteArrayToInt_Little(v0, 4)  -> must equal v10 (= 1)
   *   arraycopy(v0, 12, ..., 0, 32)      -> setCancelable = cam pubkey
   *   arraycopy(v0, 44, ..., 0, 32)      -> AlertDialog   = cam salt    */
  int32_t status = *(int32_t *)(ioctl_buf + 0);
  int32_t valid = *(int32_t *)(ioctl_buf + 4);
  int32_t word3 = *(int32_t *)(ioctl_buf + 8);
  uint8_t *cam_pub = (uint8_t *)(ioctl_buf + 12);
  uint8_t *cam_salt = (uint8_t *)(ioctl_buf + 44);
  LOG("0x821: status=%d valid=%d word3=%d", status, valid, word3);
  hexlog("cam_pub", cam_pub, 32);
  hexlog("cam_salt", cam_salt, 32);
  if (status != 0 || valid != 1)
    DIE("0x821 negative ack: status=%d valid=%d", status, valid);

  /* shared = X25519(my_priv, cam_pub) */
  uint8_t shared[32];
  if (scalarmult(shared, my_priv, cam_pub) != 0)
    DIE("crypto_scalarmult failed");
  hexlog("shared", shared, 32);

  /* PRK = HMAC-SHA256(key=cam_salt, data=shared)  - HKDF-Extract */
  if (hmac256(cc.prk, shared, 32, cam_salt) != 0)
    DIE("hmac_sha256 failed");
  hexlog("PRK", cc.prk, 32);
  cc.ready = 1;

  /* 7b) Post-handshake startup, mirroring the official app's order
   *     captured via uprobe on avSendIOCtrl. Each is best-effort: failures
   *     are logged but don't abort.
   *
   * Smali decode (2026-04-30) confirmed structures:
   *   0x7be = [u32 LE Camera-int-field][4 zeros]   (field unknown - try
   *           VTECH_AUTH_ACK_VAL env to sweep candidate values; default 1
   *           preserves prior behavior.)
   *   0x328 = 4 zero bytes (matches what we already send)
   *   0x32a = ? (currently 8 zero bytes; same as we send)
   *
   * 0x719 = [u32 LE 0][u32 LE 0] = 8 zero bytes - THIS IS THE HD TRIGGER.
   *   Identified via bisection (2026-04-30 night). Without it the camera
   *   stays in 1fps-IDR-only-360p preview mode; with it we get full
   *   1920x1080 @ 15fps live H.264. The smali defines it in
   *   `Lo/setThumb$RemoteActionCompatParcelizer;->RemoteActionCompatParcelizer(I)[B`
   *   - DexGuard-renamed from a "switch to live streaming" function.
   *   Camera doesn't ack it (no 0x71a observed) - fire-and-forget mode-set.
   *
   * Tested adjacent IOCtrls 0x713 (8B zeros) and 0x75a (4B zeros) which
   * the app also sends - bisection showed both are irrelevant to HD,
   * removed.
   */
  {
    uint32_t auth_ack_val = (uint32_t)(getenv("VTECH_AUTH_ACK_VAL")
                                           ? atoi(getenv("VTECH_AUTH_ACK_VAL"))
                                           : 1);
    char buf_7be[8] = {0};
    *(uint32_t *)buf_7be = auth_ack_val;
    rc = send_ioctl(av, 0x7be, buf_7be, 8);
    LOG("avSendIOCtrl(0x7be auth_ack[u32=%u]    8B) = %d", auth_ack_val, rc);
    usleep(30 * 1000);

    struct {
      uint32_t code;
      const char *name;
      int len;
      uint8_t b0;
    } post_hs[] = {
        {0x328, "GETSUPPORTSTREAM", 4, 0},
        {0x328, "GETSUPPORTSTREAM", 4, 0}, /* app sends twice */
        {0x32a, "GETAUDIOOUTFORMAT", 8, 0},
        {0x74b, "VTECH_unknown_74b", 4, 0},
        {0x7a4, "VTECH_unknown_7a4", 4, 0},
        {0x7b0, "VTECH_unknown_7b0", 4, 0},
        {0x733, "VTECH_unknown_733", 4, 0},
        {0x7d6, "VTECH_unknown_7d6", 4, 0},
        {0x719, "VTECH_HD_TRIGGER", 8, 0}, /* HD live stream switch */
        {0x300, "AUDIOSTART", 8, 0},       /* IPCAM_AUDIOSTART_REQ */
        {0x1ff, "IPCAM_START", 8, 0},
    };
    char buf16[16] = {0};
    for (size_t i = 0; i < sizeof(post_hs) / sizeof(post_hs[0]); i++) {
      memset(buf16, 0, sizeof(buf16));
      buf16[0] = post_hs[i].b0;
      rc = send_ioctl(av, post_hs[i].code, buf16, post_hs[i].len);
      LOG("avSendIOCtrl(0x%03x %-22s %dB) = %d", post_hs[i].code,
          post_hs[i].name, post_hs[i].len, rc);
      usleep(30 * 1000);
    }
    /* Safety: stop any lullaby left running on the camera (e.g. by the
     * parent handset or the app's timer) as soon as we connect. */
    {
      uint8_t lstop[8] = {0};
      *(int32_t *)(lstop + 4) = -1;
      int lrc = send_ioctl(av, 0x735, (const char *)lstop, 8);
      LOG("avSendIOCtrl(0x735 lullaby-stop-on-connect) = %d", lrc);
    }
  }

  /* 7c) Optional IOCtrl-drain phase - diagnostic for HD investigation.
   *
   * Bridge gets 1fps IDR-only because the camera is in a default
   * preview/snapshot mode, NOT because of any client-side dispatcher
   * setting (verified via HD-probe: +0x1f84 is already 1 after the
   * existing handshake). The official app must send a follow-up IOCtrl
   * after GETSUPPORTSTREAM to switch the camera to live HD; we don't
   * yet know which one.
   *
   * Set VTECH_DRAIN_IOCTL_SEC=10 to poll avRecvIOCtrl for N seconds and
   * log every response type+len+payload. That reveals what GETSUPPORTSTREAM
   * returns and what other IOCtrls the camera sends spontaneously.
   *
   * stdout is the H.264 stream - drain output goes to stderr (alongside
   * the normal LOG() lines), so production piping (`bridge | ffmpeg`)
   * keeps working. */
  {
    int drain_sec = getenv("VTECH_DRAIN_IOCTL_SEC")
                        ? atoi(getenv("VTECH_DRAIN_IOCTL_SEC"))
                        : 0;
    if (drain_sec > 0) {
      char drain_buf[2048];
      time_t drain_start = time(NULL);
      int seen = 0;
      LOG("=== draining IOCtrl responses for %ds ===", drain_sec);
      while (time(NULL) - drain_start < drain_sec) {
        uint32_t type = 0;
        int n = recv_ioctl(av, &type, drain_buf, sizeof(drain_buf), 100);
        if (n < 0)
          continue;
        seen++;
        char hex[3 * 32 + 1] = {0};
        int show = n < 32 ? n : 32;
        for (int i = 0; i < show; i++)
          snprintf(hex + i * 3, 4, "%02x ", (uint8_t)drain_buf[i]);
        LOG("IOCtrl-rx #%d: type=0x%03x len=%d  %s%s", seen, type, n, hex,
            n > 32 ? "..." : "");
      }
      LOG("=== drain done (saw %d IOCtrl responses) ===", seen);
    }
  }

  /* 7c2) Event pump — from here on the pump thread owns avRecvIOCtrl and
   * turns camera pushes into [bridge] EVENT log lines (see ioctl_pump_fn).
   * Started after the direct-recv sites above (0x821 handshake, drain
   * diagnostic) so those keep working unchanged. */
  pthread_t pump_thread;
  int pump_started = 0;
  {
    ioctl_pump_ctx_t pctx = {libAV, av};
    if (pthread_create(&pump_thread, NULL, ioctl_pump_fn, &pctx) != 0) {
      LOG("event pump pthread_create failed - pushes not logged");
    } else {
      pump_started = 1;
    }
  }

  /* 7d) Audio thread — drains avRecvAudioData and (in production mode)
   * writes decrypted G.711 plaintext to a fifo for ffmpeg to mux. See
   * audio_thread_fn comment for the env-var matrix. */
  pthread_t audio_thread;
  audio_thread_ctx_t actx = {0};
  int audio_thread_started = 0;
  {
    const char *audio_fifo = getenv("VTECH_AUDIO_FIFO");
    int audio_probe_sec = getenv("VTECH_AUDIO_PROBE_SEC")
                              ? atoi(getenv("VTECH_AUDIO_PROBE_SEC"))
                              : 0;
    if (audio_fifo || audio_probe_sec > 0) {
      av_recv_audio_fn recv_audio =
          (av_recv_audio_fn)dlsym(libAV, "avRecvAudioData");
      if (!recv_audio) {
        LOG("avRecvAudioData not found in libAVAPIs — audio disabled");
      } else {
        actx.av = av;
        actx.recv_audio = recv_audio;
        actx.cc = &cc;
        /* If a fifo is set we run forever; if probe-only, run for the
         * configured probe duration. */
        actx.duration_sec = audio_fifo ? 0 : audio_probe_sec;
        actx.out_path = audio_fifo;
        const char *debug_media = getenv("VTECH_DEBUG_MEDIA");
        actx.log_first_n =
            (debug_media && strcmp(debug_media, "1") == 0)
                ? (audio_probe_sec > 0 ? 20 : 5)
                : 0;
        /* The audio thread does its own fopen() on the fifo (which blocks
         * until ffmpeg opens the read end). Doing it here on the main
         * thread would deadlock with ffmpeg's serial input-open. */
        if (pthread_create(&audio_thread, NULL, audio_thread_fn, &actx) != 0) {
          LOG("audio pthread_create failed — audio disabled");
        } else {
          audio_thread_started = 1;
        }
      }
    }
  }

  /* 7e) Talk uplink thread (optional, two-way audio).
   * VTECH_TALK_CTRL=<fifo>  ctrl commands ("start"/"stop")
   * VTECH_TALK_PCM=<fifo>   8 kHz s16le mono mic PCM
   * VTECH_TALK_CODEC=N      encoder codec id (default 141 = SPEEX)
   * VTECH_TALK_RATE=N       sample rate (default 8000)
   * See talk_thread_fn header comment for the protocol. */
  pthread_t talk_thread;
  int talk_thread_started = 0;
  talk_ctx_t tctx;
  memset(&tctx, 0, sizeof(tctx));
  {
    const char *talk_ctrl = getenv("VTECH_TALK_CTRL");
    const char *talk_pcm = getenv("VTECH_TALK_PCM");
    if (talk_ctrl && talk_pcm) {
      /* Preload the encoder lib (RTLD_GLOBAL) so AUDIO_ENC_* resolve via
       * RTLD_DEFAULT inside the talk thread. */
      void *libMC =
          dlopen("/data/local/tmp/libMediaConvert.so", RTLD_NOW | RTLD_GLOBAL);
      if (libMC)
        LOG("dlopen ok: /data/local/tmp/libMediaConvert.so (talk encoder)");
      else
        LOG("WARNING: libMediaConvert.so not loadable (%s) - talk disabled",
            dlerror());
      tctx.libIOTC = libIOTC;
      tctx.libAV = libAV;
      tctx.sid = session;
      tctx.av = av;
      tctx.send_ioctl = send_ioctl;
      tctx.ctrl_fifo = talk_ctrl;
      tctx.pcm_fifo = talk_pcm;
      tctx.codec =
          getenv("VTECH_TALK_CODEC") ? atoi(getenv("VTECH_TALK_CODEC")) : 141;
      tctx.sample_rate =
          getenv("VTECH_TALK_RATE") ? atoi(getenv("VTECH_TALK_RATE")) : 8000;
      /* DTLS auth password: VTECH_TALK_PWD overrides; default to the same
       * device password the video channel uses, then fall back to authkey. */
      {
        const char *tp = getenv("VTECH_TALK_PWD");
        const char *ak = getenv("VTECH_AUTHKEY");
        if (tp && *tp)
          tctx.password = tp;
        else if (password && *password)
          tctx.password = password;
        else if (ak && *ak)
          tctx.password = ak;
        else
          tctx.password = "";
      }
      if (pthread_create(&talk_thread, NULL, talk_thread_fn, &tctx) != 0) {
        LOG("talk pthread_create failed - talk disabled");
      } else {
        talk_thread_started = 1;
      }
    }
  }

  /* 8) Receive frames and decrypt. */
  LOG("=== receiving frames for %d s ===", duration);
  char *buf = malloc(FRAME_BUF_SIZE);
  uint8_t *ptbuf = malloc(FRAME_BUF_SIZE);
  if (!buf || !ptbuf) {
    free(buf);
    free(ptbuf);
    DIE("out of memory for %d MiB frame buffers", FRAME_BUF_SIZE / (1024 * 1024));
  }
  char info[24];
  uint32_t idx = 0;
  uint32_t frame_no = 0;
  int frames = 0, decrypted = 0, decrypt_fail = 0, passthrough = 0;
  int err_count = 0;
  int last_err = 0;
  time_t start = time(NULL);
  while (duration == 0 || time(NULL) - start < duration) {
    rc = recv_frame(av, buf, FRAME_BUF_SIZE, NULL, NULL, info, 24, &idx,
                    &frame_no);
    if (rc < 0) {
      err_count++;
      if (rc != last_err) {
        LOG("recv_frame err=%d (0x%x)", rc, (unsigned)rc);
        last_err = rc;
      }
      usleep(20 * 1000);
      continue;
    }
    frames++;
    const uint8_t *out_buf = (uint8_t *)buf;
    int out_len = rc;

    /* Encrypted frames are always >= 60 bytes (key+nonce+tag minimum).
     * Smaller frames are banner-mode passthrough (or impossible). */
    if (cc.ready && rc >= 60) {
      int n = decrypt_frame(&cc, (uint8_t *)buf, rc, ptbuf, FRAME_BUF_SIZE);
      if (n >= 0) {
        out_buf = ptbuf;
        out_len = n;
        decrypted++;
      } else {
        /* Decrypt failed - could be unencrypted banner frame mixed in
         * during transition, or genuine corruption. Drop and log. */
        decrypt_fail++;
        if (decrypt_fail <= 5)
          LOG("decrypt fail rc=%d frame#%d size=%d", n, frames, rc);
        continue;
      }
    } else {
      passthrough++;
    }

    if (frames <= 5 || frames % 30 == 0) {
      uint16_t codec = *(uint16_t *)info;
      LOG("frame#%d codec=%u in=%d out=%d (dec=%d pass=%d fail=%d)", frames,
          codec, rc, out_len, decrypted, passthrough, decrypt_fail);
    }
    static const unsigned char prefix[4] = {0, 0, 0, 1};
    if (out_len >= 4 && out_buf[0] == 0 && out_buf[1] == 0 && out_buf[2] == 0) {
      if (out_buf[3] == 1) {
        /* Annex-B already, write as-is */
        fwrite(out_buf, 1, out_len, stdout);
      } else {
        fwrite(prefix, 1, 4, stdout);
        fwrite(out_buf + 4, 1, out_len - 4, stdout);
      }
    } else {
      fwrite(prefix, 1, 4, stdout);
      fwrite(out_buf, 1, out_len, stdout);
    }
    fflush(stdout);
  }
  LOG("totals: frames=%d  decrypted=%d  passthrough=%d  decrypt_fail=%d  "
      "err=%d  last_err=%d (0x%x)",
      frames, decrypted, passthrough, decrypt_fail, err_count, last_err,
      (unsigned)last_err);
  free(buf);
  free(ptbuf);
  if (talk_thread_started) {
    tctx.stop = 1;
    pthread_join(talk_thread, NULL);
  }
  if (pump_started) {
    g_iq_stop = 1;
    pthread_cond_broadcast(&g_iq_cv);
    pthread_join(pump_thread, NULL);
  }
  if (audio_thread_started)
    pthread_join(audio_thread, NULL);
  return 0;
}
