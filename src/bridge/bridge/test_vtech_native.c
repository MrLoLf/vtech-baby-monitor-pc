/* Device-free unit tests for the pure helpers in vtech_native.c.
 *
 * Build (host x86-64, no ARM/TUTK needed - the SDK is only dlopen'd at
 * runtime, never at compile time):
 *   cc -std=gnu11 -Wall -Wextra -g -O1 \
 *      -fsanitize=address,undefined -pthread \
 *      test_vtech_native.c -o test_vtech_native -ldl
 *   ./test_vtech_native
 *
 * The helpers under test are static inside vtech_native.c, so we include
 * the implementation directly. Runs under ASan/LSan in CI as a leak check.
 */
#define _GNU_SOURCE
#include "vtech_native.c" /* static helpers: load_license_key, decrypt_frame, ioctlq_* */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      g_failures++;                                                             \
    }                                                                          \
  } while (0)

/* ---- helpers ---- */

static char *write_tmp(const char *content) {
  char path[] = "/tmp/vtech_test_XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0);
  FILE *fp = fdopen(fd, "w");
  assert(fp);
  fputs(content, fp);
  fclose(fp);
  /* Return a stable copy from a fixed pool (no malloc -> no LSan noise;
   * tests consume each path immediately). */
  static char pool[16][64];
  static int pool_i = 0;
  snprintf(pool[pool_i % 16], sizeof(pool[0]), "%s", path);
  return pool[pool_i++ % 16];
}

/* ---- load_license_key ---- */

static void test_license_missing_file(void) {
  CHECK(load_license_key("/nonexistent/license/key") == NULL);
}

static void test_license_raw_key(void) {
  char *path = write_tmp("ABCDEF0123456789\n");
  char *k = load_license_key(path);
  CHECK(k && strcmp(k, "ABCDEF0123456789") == 0);
  free(k);
  unlink(path);
}

static void test_license_raw_key_with_equals(void) {
  /* Raw license strings may contain '=' and must be preserved verbatim. */
  char *path = write_tmp("aa=bb/cc\n");
  char *k = load_license_key(path);
  CHECK(k && strcmp(k, "aa=bb/cc") == 0);
  free(k);
  unlink(path);
}

static void test_license_dotenv(void) {
  char *path = write_tmp("# comment\n\n  LICENSE_KEY=\"quoted key 123\"  \n"
                         "KEY=ignored-second\n");
  char *k = load_license_key(path);
  CHECK(k && strcmp(k, "quoted key 123") == 0);
  free(k);
  unlink(path);
}

static void test_license_key_prefix(void) {
  char *path = write_tmp("KEY='single quoted'\n");
  char *k = load_license_key(path);
  CHECK(k && strcmp(k, "single quoted") == 0);
  free(k);
  unlink(path);
}

static void test_license_empty_file(void) {
  char *path = write_tmp("# only a comment\n\n");
  CHECK(load_license_key(path) == NULL);
  unlink(path);
}

/* ---- decrypt_frame ----
 *
 * We stub the two libsodium function pointers. The XOR stub fills its
 * output with m XOR 0xAA; the AEAD stub validates that the caller
 * reassembled ct||tag correctly and that key/nonce point at the right
 * frame offsets, then "decrypts" to a known plaintext.
 */

static uint8_t g_seen_key[32];
static const uint8_t *g_seen_nonce = NULL;
static uint8_t g_seen_ctag[256];
static unsigned long long g_seen_ctag_len = 0;
static int g_aead_rc = 0;

static int xor_stub(unsigned char *c, const unsigned char *m,
                    unsigned long long mlen, const unsigned char *n,
                    const unsigned char *k) {
  (void)n;
  (void)k;
  for (unsigned long long i = 0; i < mlen; i++)
    c[i] = m[i] ^ 0xAA;
  return 0;
}

static int aead_stub(unsigned char *m, unsigned long long *mlen_p,
                     unsigned char *nsec, const unsigned char *c,
                     unsigned long long clen, const unsigned char *ad,
                     unsigned long long adlen, const unsigned char *npub,
                     const unsigned char *k) {
  (void)nsec;
  (void)ad;
  (void)adlen;
  memcpy(g_seen_key, k, 32);
  g_seen_nonce = npub;
  g_seen_ctag_len = clen;
  memset(g_seen_ctag, 0, sizeof(g_seen_ctag));
  memcpy(g_seen_ctag, c, clen < sizeof(g_seen_ctag) ? clen : sizeof(g_seen_ctag));
  if (g_aead_rc != 0)
    return g_aead_rc;
  /* fake plaintext: first byte only, proves out-buffer usage */
  m[0] = 0x42;
  *mlen_p = 1;
  return 0;
}

static crypto_ctx_t make_cc(void) {
  crypto_ctx_t cc;
  memset(&cc, 0, sizeof(cc));
  cc.chacha20_ietf_xor = xor_stub;
  cc.chacha20poly1305_decrypt = aead_stub;
  cc.ready = 1;
  memset(cc.prk, 0x11, sizeof(cc.prk));
  return cc;
}

static void make_frame(uint8_t *frame, int enc_key0, int total_len) {
  memset(frame, 0, total_len);
  frame[0] = (uint8_t)enc_key0;  /* enc_key[0] */
  frame[32] = 0x77;              /* nonce[0] */
  frame[44] = 0x99;              /* tag[0] */
  frame[60] = 0xEE;              /* ct[0] */
}

static void test_decrypt_frame_too_short(void) {
  crypto_ctx_t cc = make_cc();
  uint8_t frame[64] = {0}, out[64];
  CHECK(decrypt_frame(&cc, frame, 59, out, sizeof(out)) == -1);
}

static void test_decrypt_frame_out_cap(void) {
  crypto_ctx_t cc = make_cc();
  uint8_t frame[128] = {0}, out[8];
  /* frame_len=128 -> ct_len=68, needs 68+16=84 > 8 */
  CHECK(decrypt_frame(&cc, frame, 128, out, sizeof(out)) == -2);
}

static void test_decrypt_frame_ok(void) {
  crypto_ctx_t cc = make_cc();
  uint8_t frame[128];
  make_frame(frame, 0x5A, 128);
  uint8_t out[256];
  g_aead_rc = 0;
  int n = decrypt_frame(&cc, frame, 128, out, sizeof(out));
  CHECK(n == 1);
  CHECK(out[0] == 0x42);
  /* Recovered per-frame key must equal enc_key XOR prk-stream:
   * with the stub (m ^ 0xAA) that is frame[0] ^ 0xAA. */
  CHECK(g_seen_key[0] == (frame[0] ^ 0xAA));
  /* nonce must point into the frame at +32 */
  CHECK(g_seen_nonce == frame + 32);
  /* ct||tag reassembly: first ct byte 0xEE, tag[0] 0x99 sits at offset
   * ct_len (=128-60=68) in the assembled buffer. */
  CHECK(g_seen_ctag[0] == 0xEE);
  CHECK(g_seen_ctag[68] == 0x99);
  CHECK(g_seen_ctag_len == (unsigned long long)(128 - 60 + 16));
}

static void test_decrypt_frame_key_xor(void) {
  /* Same as above with a different enc_key byte to prove the XOR path
   * actually depends on the frame contents. */
  crypto_ctx_t cc = make_cc();
  uint8_t frame[80];
  make_frame(frame, 0x3C, 80);
  uint8_t out[64];
  g_aead_rc = 0;
  int n = decrypt_frame(&cc, frame, 80, out, sizeof(out));
  CHECK(n == 1);
  CHECK(g_seen_key[0] == (0x3C ^ 0xAA));
}

static void test_decrypt_frame_auth_fail(void) {
  crypto_ctx_t cc = make_cc();
  uint8_t frame[128];
  make_frame(frame, 0x5A, 128);
  uint8_t out[256];
  g_aead_rc = -1; /* simulate Poly1305 auth failure */
  CHECK(decrypt_frame(&cc, frame, 128, out, sizeof(out)) == -5);
  g_aead_rc = 0;
}

/* ---- ioctlq ----
 *
 * No reset/size API exists in production code, so tests drain the queue
 * manually under the mutex. */

static void iq_drain(void) {
  pthread_mutex_lock(&g_iq_mtx);
  g_iq_head = g_iq_tail = g_iq_count = 0;
  pthread_mutex_unlock(&g_iq_mtx);
}

static void test_ioctlq_push_pop_fifo(void) {
  iq_drain();
  ioctlq_push(0x7a2, "ab", 2);
  ioctlq_push(0x735, "cd", 2);
  uint32_t op = 0;
  char buf[32];
  int n = ioctlq_pop(&op, buf, sizeof(buf), 100);
  CHECK(n == 2);
  CHECK(op == 0x7a2);
  CHECK(memcmp(buf, "ab", 2) == 0);
  n = ioctlq_pop(&op, buf, sizeof(buf), 100);
  CHECK(n == 2);
  CHECK(op == 0x735);
  CHECK(memcmp(buf, "cd", 2) == 0);
  iq_drain();
}

static void test_ioctlq_pop_empty_times_out(void) {
  /* Regression test for the ctrl-thread hang: an empty queue must return
   * -1 when the timeout expires, never block forever. */
  iq_drain();
  uint32_t op = 0;
  char buf[32];
  int t0 = (int)time(NULL);
  int n = ioctlq_pop(&op, buf, sizeof(buf), 200);
  int dt = (int)time(NULL) - t0;
  CHECK(n == -1);
  CHECK(dt >= 0 && dt < 5);
}

static void test_ioctlq_full_drops_oldest(void) {
  iq_drain();
  /* Fill past capacity: push() must drop the oldest entry, never block. */
  for (int i = 0; i < IOCTLQ_CAP + 3; i++) {
    char pl[2] = {(char)('A' + (i % 26)), 0};
    ioctlq_push(0x100 + (uint32_t)i, pl, 1);
  }
  uint32_t op = 0;
  char buf[32];
  /* Oldest 3 were dropped; first pop must be item #3 ('D'). */
  int n = ioctlq_pop(&op, buf, sizeof(buf), 100);
  CHECK(n == 1);
  CHECK(op == 0x103);
  CHECK(buf[0] == 'D');
  iq_drain();
}

static void *pusher(void *arg) {
  (void)arg;
  usleep(100 * 1000); /* let the popper block first */
  ioctlq_push(0x7ac, "wake", 4);
  return NULL;
}

static void test_ioctlq_wakeup_from_other_thread(void) {
  iq_drain();
  pthread_t th;
  pthread_create(&th, NULL, pusher, NULL);
  uint32_t op = 0;
  char buf[32];
  int n = ioctlq_pop(&op, buf, sizeof(buf), 3000);
  pthread_join(th, NULL);
  CHECK(n == 4);
  CHECK(op == 0x7ac);
  CHECK(memcmp(buf, "wake", 4) == 0);
  iq_drain();
}

int main(void) {
  test_license_missing_file();
  test_license_raw_key();
  test_license_raw_key_with_equals();
  test_license_dotenv();
  test_license_key_prefix();
  test_license_empty_file();
  test_decrypt_frame_too_short();
  test_decrypt_frame_out_cap();
  test_decrypt_frame_ok();
  test_decrypt_frame_key_xor();
  test_decrypt_frame_auth_fail();
  test_ioctlq_push_pop_fifo();
  test_ioctlq_pop_empty_times_out();
  test_ioctlq_full_drops_oldest();
  test_ioctlq_wakeup_from_other_thread();
  if (g_failures) {
    fprintf(stderr, "%d CHECK(s) FAILED\n", g_failures);
    return 1;
  }
  printf("all C unit tests passed\n");
  return 0;
}