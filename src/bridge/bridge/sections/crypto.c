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

