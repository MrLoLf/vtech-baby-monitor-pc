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

