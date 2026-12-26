#ifndef AAP_TLS_H
#define AAP_TLS_H

#include <stddef.h>
#include <stdint.h>

typedef struct aap_tls aap_tls;

// Create a TLS 1.2 client context using cert + private key from `pem_path`.
aap_tls *aap_tls_create(const char *pem_path);
void     aap_tls_destroy(aap_tls *t);

// Feed incoming TLS handshake bytes from the phone (may be NULL/0 on first call).
// Writes outgoing TLS handshake bytes into `out` (up to `out_cap`) and sets `*out_len`.
// Returns: 1 = handshake complete, 0 = needs more data, -1 = error.
int aap_tls_handshake_step(aap_tls *t, const uint8_t *in, size_t in_len,
                           uint8_t *out, size_t out_cap, size_t *out_len);

// Encrypt plaintext into TLS record(s). Returns 0 on success, -1 on error.
int aap_tls_wrap(aap_tls *t, const uint8_t *plain, size_t plain_len,
                 uint8_t *out, size_t out_cap, size_t *out_len);

// Decrypt incoming TLS record(s) into plaintext. Returns 0 on success, -1 on error.
int aap_tls_unwrap(aap_tls *t, const uint8_t *cipher, size_t cipher_len,
                   uint8_t *out, size_t out_cap, size_t *out_len);

const char *aap_tls_ciphersuite(aap_tls *t);

#endif
