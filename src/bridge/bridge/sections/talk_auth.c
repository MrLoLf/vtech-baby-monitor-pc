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

