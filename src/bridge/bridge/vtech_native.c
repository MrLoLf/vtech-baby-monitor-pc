/* VTech Baby Pro native bridge (Android arm64).
 *
 * Uses the official VTech app's TUTK SDK 4.x via dlopen + libsodium for
 * the camera-side X25519 + ChaCha20-Poly1305 handshake.
 *
 * The implementation lives in the sections/ directory, one file per logical
 * concern, unity-included here so this file stays ONE translation unit: the
 * unit tests (test_vtech_native.c) and the Android cgo build
 * (internal/native/native_android.c) include THIS file and rely on the
 * static helpers being visible. Include order matters (declarations must
 * precede uses) and mirrors the original single-file layout.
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

#include "sections/license_key.c"   /* license-key file parsing */
#include "sections/sdk_types.c"     /* TUTK SDK typedefs + arg structs */
#include "sections/sodium_types.c"  /* libsodium function typedefs */
#include "sections/dynload.c"       /* dlopen/dlsym helpers, LOG/DIE, hexlog */
#include "sections/crypto.c"        /* ChaCha20-Poly1305 frame decryption */
#include "sections/audio_thread.c"  /* downlink audio thread */
#include "sections/talk_ctx.c"      /* talk uplink context */
#include "sections/talk_auth.c"     /* DTLS auth callbacks + talk_stop */
#include "sections/event_pump.c"    /* unsolicited-IOCtrl pump + ioctl queue */
#include "sections/settings_cmds.c" /* ctrl-fifo settings command handlers */
#include "sections/talk_session.c"  /* two-way talk session */
#include "sections/talk_thread.c"   /* ctrl-fifo command thread */
#include "sections/bridge_main.c"   /* vtech_bridge_run: handshake + frame loop */