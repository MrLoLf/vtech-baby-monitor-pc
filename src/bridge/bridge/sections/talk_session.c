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

