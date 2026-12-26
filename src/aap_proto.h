#ifndef AAP_PROTO_H
#define AAP_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} pb_buf;

static inline void pb_init(pb_buf *b) { b->buf = NULL; b->len = 0; b->cap = 0; }
static inline void pb_free(pb_buf *b) { free(b->buf); b->buf = NULL; b->len = b->cap = 0; }

static inline int pb_reserve(pb_buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return 0;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + extra) nc *= 2;
    uint8_t *nb = (uint8_t *)realloc(b->buf, nc);
    if (!nb) return -1;
    b->buf = nb;
    b->cap = nc;
    return 0;
}

static inline void pb_write_raw(pb_buf *b, const void *p, size_t n) {
    if (n == 0 || pb_reserve(b, n) != 0) return;
    memcpy(b->buf + b->len, p, n);
    b->len += n;
}

static inline void pb_varint(pb_buf *b, uint64_t v) {
    uint8_t tmp[10];
    size_t n = 0;
    while (v >= 0x80) { tmp[n++] = (uint8_t)((v & 0x7F) | 0x80); v >>= 7; }
    tmp[n++] = (uint8_t)v;
    pb_write_raw(b, tmp, n);
}

static inline void pb_tag(pb_buf *b, uint32_t field, uint32_t wire) {
    pb_varint(b, ((uint64_t)field << 3) | wire);
}

static inline void pb_uint(pb_buf *b, uint32_t field, uint64_t v) {
    pb_tag(b, field, 0);
    pb_varint(b, v);
}

static inline void pb_int(pb_buf *b, uint32_t field, int64_t v) {
    pb_tag(b, field, 0);
    pb_varint(b, (uint64_t)v);
}

static inline void pb_bool(pb_buf *b, uint32_t field, int v) {
    pb_uint(b, field, v ? 1 : 0);
}

static inline void pb_bytes(pb_buf *b, uint32_t field, const void *data, size_t n) {
    pb_tag(b, field, 2);
    pb_varint(b, n);
    pb_write_raw(b, data, n);
}

static inline void pb_str(pb_buf *b, uint32_t field, const char *s) {
    pb_bytes(b, field, s, strlen(s));
}

static inline void pb_msg(pb_buf *b, uint32_t field, const pb_buf *sub) {
    pb_bytes(b, field, sub->buf, sub->len);
}

// Minimal reader: find first varint or bytes field by field number
static inline int pb_read_varint(const uint8_t *p, size_t n, size_t *pos, uint64_t *out) {
    uint64_t r = 0;
    int shift = 0;
    while (*pos < n && shift < 64) {
        uint8_t c = p[(*pos)++];
        r |= (uint64_t)(c & 0x7F) << shift;
        if ((c & 0x80) == 0) { *out = r; return 0; }
        shift += 7;
    }
    return -1;
}

static inline int pb_get_varint(const uint8_t *p, size_t n, uint32_t target_field, uint64_t *out) {
    size_t pos = 0;
    while (pos < n) {
        uint64_t key = 0;
        if (pb_read_varint(p, n, &pos, &key) != 0) break;
        uint32_t f = (uint32_t)(key >> 3);
        uint32_t w = (uint32_t)(key & 7);
        if (w == 0) {
            uint64_t v = 0;
            if (pb_read_varint(p, n, &pos, &v) != 0) break;
            if (f == target_field) { *out = v; return 0; }
        } else if (w == 1) {
            if (pos + 8 > n) break;
            pos += 8;
        } else if (w == 2) {
            uint64_t len = 0;
            if (pb_read_varint(p, n, &pos, &len) != 0 || pos + len > n) break;
            pos += (size_t)len;
        } else if (w == 5) {
            if (pos + 4 > n) break;
            pos += 4;
        } else break;
    }
    return -1;
}

static inline int pb_get_bytes(const uint8_t *p, size_t n, uint32_t target_field,
                               const uint8_t **out_p, size_t *out_n) {
    size_t pos = 0;
    while (pos < n) {
        uint64_t key = 0;
        if (pb_read_varint(p, n, &pos, &key) != 0) break;
        uint32_t f = (uint32_t)(key >> 3);
        uint32_t w = (uint32_t)(key & 7);
        if (w == 0) {
            uint64_t v = 0;
            if (pb_read_varint(p, n, &pos, &v) != 0) break;
        } else if (w == 1) {
            if (pos + 8 > n) break;
            pos += 8;
        } else if (w == 2) {
            uint64_t len = 0;
            if (pb_read_varint(p, n, &pos, &len) != 0 || pos + len > n) break;
            if (f == target_field) { *out_p = p + pos; *out_n = (size_t)len; return 0; }
            pos += (size_t)len;
        } else if (w == 5) {
            if (pos + 4 > n) break;
            pos += 4;
        } else break;
    }
    return -1;
}

#endif
