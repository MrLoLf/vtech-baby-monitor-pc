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
