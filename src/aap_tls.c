#include "aap_tls.h"

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} mem_q;

static void mq_free(mem_q *q) { free(q->buf); q->buf = NULL; q->len = q->cap = 0; }
static int mq_push(mem_q *q, const uint8_t *d, size_t n) {
    if (n == 0) return 0;
    if (q->len + n > q->cap) {
        size_t nc = q->cap ? q->cap * 2 : 16384;
        while (nc < q->len + n) nc *= 2;
        uint8_t *nb = (uint8_t *)realloc(q->buf, nc);
        if (!nb) return -1;
        q->buf = nb;
        q->cap = nc;
    }
    memcpy(q->buf + q->len, d, n);
    q->len += n;
    return 0;
}
static size_t mq_pop(mem_q *q, uint8_t *dst, size_t max_n) {
    size_t n = q->len < max_n ? q->len : max_n;
    if (n > 0) {
        memcpy(dst, q->buf, n);
        memmove(q->buf, q->buf + n, q->len - n);
        q->len -= n;
    }
    return n;
}

struct aap_tls {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt own_cert;
    mbedtls_pk_context own_key;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mem_q rx_q; // ciphertext from phone -> mbedtls
    mem_q tx_q; // ciphertext from mbedtls -> phone
    int done;
};

static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    aap_tls *t = (aap_tls *)ctx;
    if (mq_push(&t->tx_q, buf, len) != 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return (int)len;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    aap_tls *t = (aap_tls *)ctx;
    if (t->rx_q.len == 0) return MBEDTLS_ERR_SSL_WANT_READ;
    return (int)mq_pop(&t->rx_q, buf, len);
}

static char *extract_pem_blocks(const char *src, const char *begin_mark, const char *end_mark, size_t *out_len) {
    size_t cap = strlen(src) + 2;
    char *dst = (char *)malloc(cap);
    if (!dst) return NULL;
    size_t len = 0;
    const char *p = src;
    while ((p = strstr(p, begin_mark)) != NULL) {
        const char *e = strstr(p, end_mark);
        if (!e) break;
        e += strlen(end_mark);
        if (*e == '\r') e++;
        if (*e == '\n') e++;
        size_t chunk = (size_t)(e - p);
        memcpy(dst + len, p, chunk);
        len += chunk;
        p = e;
    }
    dst[len] = '\0';
    *out_len = len;
    return dst;
}

aap_tls *aap_tls_create(const char *pem_path) {
    FILE *f = fopen(pem_path, "rb");
    if (!f) {
        fprintf(stderr, "[aap-tls] cannot open %s\n", pem_path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 1024 * 1024) { fclose(f); return NULL; }
    char *raw = (char *)malloc((size_t)fsz + 1);
    if (!raw || fread(raw, 1, (size_t)fsz, f) != (size_t)fsz) { fclose(f); free(raw); return NULL; }
    raw[fsz] = '\0';
    fclose(f);

    size_t cert_len = 0, key_len = 0;
    char *cert_pem = extract_pem_blocks(raw, "-----BEGIN CERTIFICATE-----", "-----END CERTIFICATE-----", &cert_len);
    char *key_pem = extract_pem_blocks(raw, "-----BEGIN PRIVATE KEY-----", "-----END PRIVATE KEY-----", &key_len);
    if (key_len == 0) {
        free(key_pem);
        key_pem = extract_pem_blocks(raw, "-----BEGIN RSA PRIVATE KEY-----", "-----END RSA PRIVATE KEY-----", &key_len);
    }
    if (key_len == 0) {
        free(key_pem);
        key_pem = extract_pem_blocks(raw, "-----BEGIN EC PRIVATE KEY-----", "-----END EC PRIVATE KEY-----", &key_len);
    }
    free(raw);

    aap_tls *t = (aap_tls *)calloc(1, sizeof *t);
    if (!t) { free(cert_pem); free(key_pem); return NULL; }
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    mbedtls_x509_crt_init(&t->own_cert);
    mbedtls_pk_init(&t->own_key);
    mbedtls_entropy_init(&t->entropy);
    mbedtls_ctr_drbg_init(&t->ctr_drbg);

    const char *pers = "aa2cp-u2ac";
    int rc = mbedtls_ctr_drbg_seed(&t->ctr_drbg, mbedtls_entropy_func, &t->entropy,
                                   (const unsigned char *)pers, strlen(pers));
    if (rc != 0) {
        fprintf(stderr, "[aap-tls] drbg seed failed: -0x%04x\n", (unsigned)(-rc));
        free(cert_pem); free(key_pem); aap_tls_destroy(t); return NULL;
    }
    rc = mbedtls_x509_crt_parse(&t->own_cert, (const unsigned char *)cert_pem, cert_len + 1);
    if (rc != 0) {
        fprintf(stderr, "[aap-tls] x509 parse failed: -0x%04x (cert_len=%zu)\n", (unsigned)(-rc), cert_len);
        free(cert_pem); free(key_pem); aap_tls_destroy(t); return NULL;
    }
    rc = mbedtls_pk_parse_key(&t->own_key, (const unsigned char *)key_pem, key_len + 1, NULL, 0);
    if (rc != 0) {
        fprintf(stderr, "[aap-tls] pk parse failed: -0x%04x (key_len=%zu)\n", (unsigned)(-rc), key_len);
        free(cert_pem); free(key_pem); aap_tls_destroy(t); return NULL;
    }
    free(cert_pem);
    free(key_pem);
    if (mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        aap_tls_destroy(t);
        return NULL;
    }
    mbedtls_ssl_conf_min_version(&t->conf, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
    mbedtls_ssl_conf_max_version(&t->conf, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
    // Phone is Android Auto on our local Wi-Fi AP; phone verifies OUR head-unit cert.
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->ctr_drbg);
    if (mbedtls_ssl_conf_own_cert(&t->conf, &t->own_cert, &t->own_key) != 0) {
        aap_tls_destroy(t);
        return NULL;
    }
    if (mbedtls_ssl_setup(&t->ssl, &t->conf) != 0) {
        aap_tls_destroy(t);
        return NULL;
    }
    mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
    return t;
}

void aap_tls_destroy(aap_tls *t) {
    if (!t) return;
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    mbedtls_x509_crt_free(&t->own_cert);
    mbedtls_pk_free(&t->own_key);
    mbedtls_ctr_drbg_free(&t->ctr_drbg);
    mbedtls_entropy_free(&t->entropy);
    mq_free(&t->rx_q);
    mq_free(&t->tx_q);
    free(t);
}

int aap_tls_handshake_step(aap_tls *t, const uint8_t *in, size_t in_len,
                           uint8_t *out, size_t out_cap, size_t *out_len) {
    *out_len = 0;
    if (in && in_len > 0) {
        if (mq_push(&t->rx_q, in, in_len) != 0) return -1;
    }
    int rc = mbedtls_ssl_handshake(&t->ssl);
    if (t->tx_q.len > 0) {
        if (t->tx_q.len > out_cap) return -1;
        *out_len = mq_pop(&t->tx_q, out, out_cap);
    }
    if (rc == 0) {
        t->done = 1;
        return 1;
    }
    if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
        return 0;
    }
    char err[128];
    mbedtls_strerror(rc, err, sizeof err);
    fprintf(stderr, "[aap-tls] handshake error -0x%04x: %s\n", (unsigned)(-rc), err);
    return -1;
}

int aap_tls_wrap(aap_tls *t, const uint8_t *plain, size_t plain_len,
                 uint8_t *out, size_t out_cap, size_t *out_len) {
    *out_len = 0;
    size_t off = 0;
    while (off < plain_len) {
        int rc = mbedtls_ssl_write(&t->ssl, plain + off, plain_len - off);
        if (rc <= 0) return -1;
        off += (size_t)rc;
    }
    if (t->tx_q.len > out_cap) return -1;
    *out_len = mq_pop(&t->tx_q, out, out_cap);
    return 0;
}

int aap_tls_unwrap(aap_tls *t, const uint8_t *cipher, size_t cipher_len,
                   uint8_t *out, size_t out_cap, size_t *out_len) {
    *out_len = 0;
    if (cipher && cipher_len > 0) {
        if (mq_push(&t->rx_q, cipher, cipher_len) != 0) return -1;
    }
    while (1) {
        if (*out_len >= out_cap) break;
        int rc = mbedtls_ssl_read(&t->ssl, out + *out_len, out_cap - *out_len);
        if (rc > 0) {
            *out_len += (size_t)rc;
            continue;
        }
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) break;
        return -1;
    }
    return 0;
}

const char *aap_tls_ciphersuite(aap_tls *t) {
    return t ? mbedtls_ssl_get_ciphersuite(&t->ssl) : "";
}
