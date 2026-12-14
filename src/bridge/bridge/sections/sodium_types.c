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

