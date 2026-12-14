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

