// bt_hfp_dbus.c — Minimal zero-dependency D-Bus 1.0 client for hfpd HFP auto-connect.
// Connects to /var/run/dbus/system_bus_socket, authenticates as root (EXTERNAL),
// and invokes net.sf.nohands.hfpd HandsFree.AddDevice + AudioGateway.Connect
// for any paired Android device in /etc/riddle.conf.
#include "bt_hfp_dbus.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static void hlog(bt_hfp_log_fn fn, void *ctx, const char *fmt, ...) {
    if (!fn) return;
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fn(ctx, buf);
}

static int is_mac(const char *s) {
    if (!s || strlen(s) < 17) return 0;
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2) {
            if (s[i] != ':') return 0;
        } else {
            if (!isxdigit((unsigned char)s[i])) return 0;
        }
    }
    return 1;
}

static void add_unique_mac(char macs[][18], int *count, int max_macs, const char *m) {
    if (*count >= max_macs || !is_mac(m)) return;
    char up[18];
    for (int i = 0; i < 17; i++) up[i] = (char)toupper((unsigned char)m[i]);
    up[17] = '\0';
    for (int i = 0; i < *count; i++) {
        if (strcmp(macs[i], up) == 0) return;
    }
    memcpy(macs[*count], up, 18);
    (*count)++;
}

int bt_hfp_load_paired_macs(char macs[][18], int max_macs) {
    int count = 0;
    FILE *f = fopen("/etc/riddle.conf", "r");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 262144) { fclose(f); return 0; }
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return 0; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    buf[rd] = '\0';
    fclose(f);

    // 1. Priority: LastConnectedDevice
    const char *p = strstr(buf, "\"LastConnectedDevice\"");
    if (p) {
        p = strchr(p + 21, '"');
        if (p && is_mac(p + 1)) add_unique_mac(macs, &count, max_macs, p + 1);
    }

    // 2. All devices in DevList (scan for "id": "XX:XX:XX:XX:XX:XX")
    const char *dl = strstr(buf, "\"DevList\"");
    if (dl) {
        const char *end = strchr(dl, ']');
        const char *cur = dl;
        while (cur && (!end || cur < end) && count < max_macs) {
            cur = strstr(cur, "\"id\"");
            if (!cur || (end && cur >= end)) break;
            cur += 4;
            const char *q = strchr(cur, '"');
            if (!q || (end && q >= end)) break;
            if (is_mac(q + 1)) add_unique_mac(macs, &count, max_macs, q + 1);
            cur = q + 1;
        }
    }

    free(buf);
    return count;
}

// ---- Minimal D-Bus 1.0 little-endian wire marshaler ---------------------------------------------

typedef struct {
    uint8_t buf[2048];
    size_t len;
} db_buf;

static void db_pad(db_buf *b, size_t align) {
    while (b->len % align != 0 && b->len < sizeof b->buf) b->buf[b->len++] = 0;
}
static void db_u8(db_buf *b, uint8_t v) {
    if (b->len < sizeof b->buf) b->buf[b->len++] = v;
}
static void db_u32(db_buf *b, uint32_t v) {
    db_pad(b, 4);
    if (b->len + 4 <= sizeof b->buf) {
        b->buf[b->len++] = (uint8_t)(v & 0xFF);
        b->buf[b->len++] = (uint8_t)((v >> 8) & 0xFF);
        b->buf[b->len++] = (uint8_t)((v >> 16) & 0xFF);
        b->buf[b->len++] = (uint8_t)((v >> 24) & 0xFF);
    }
}
static void db_str(db_buf *b, const char *s) {
    uint32_t n = (uint32_t)strlen(s);
    db_u32(b, n);
    if (b->len + n + 1 <= sizeof b->buf) {
        memcpy(b->buf + b->len, s, n);
        b->len += n;
        b->buf[b->len++] = 0;
    }
}
static void db_sig(db_buf *b, const char *s) {
    uint8_t n = (uint8_t)strlen(s);
    db_u8(b, n);
    if (b->len + n + 1 <= sizeof b->buf) {
        memcpy(b->buf + b->len, s, n);
        b->len += n;
        b->buf[b->len++] = 0;
    }
}
static void db_hdr_field(db_buf *b, uint8_t code, const char *sig, const char *val) {
    db_pad(b, 8);
    db_u8(b, code);
    db_sig(b, sig);
    if (sig[0] == 'g') db_sig(b, val);
    else db_str(b, val);
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int send_all(int fd, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, b + off, n - off, MSG_NOSIGNAL);
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int recv_all(int fd, void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    size_t off = 0;
    while (off < n) {
        ssize_t r = recv(fd, b + off, n - off, 0);
        if (r <= 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

static int dbus_open(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "/var/run/dbus/system_bus_socket");
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return -1;
    }

    // D-Bus SASL EXTERNAL auth for UID 0 ("0" -> hex "30")
    const char auth[] = "\0AUTH EXTERNAL 30\r\n";
    if (send_all(fd, auth, sizeof(auth) - 1) != 0) { close(fd); return -1; }
    char line[256];
    size_t lp = 0;
    while (lp + 1 < sizeof line) {
        char c;
        if (recv(fd, &c, 1, 0) != 1) { close(fd); return -1; }
        line[lp++] = c;
        if (lp >= 2 && line[lp - 2] == '\r' && line[lp - 1] == '\n') break;
    }
    line[lp] = '\0';
    if (strncmp(line, "OK ", 3) != 0) { close(fd); return -1; }

    const char begin[] = "BEGIN\r\n";
    if (send_all(fd, begin, sizeof(begin) - 1) != 0) { close(fd); return -1; }
    return fd;
}

// Send a METHOD_CALL and wait for the matching METHOD_RETURN or ERROR reply.
// Returns 0 on METHOD_RETURN, 1 on ERROR, -1 on transport error.
// If out_str != NULL and body starts with a D-Bus string/object-path, copies it into out_str.
static int dbus_call(int fd, uint32_t serial, const char *dest, const char *path,
                     const char *iface, const char *member, const char *body_sig,
                     const uint8_t *body, size_t body_len,
                     char *out_str, size_t out_cap) {
    db_buf hdrs;
    memset(&hdrs, 0, sizeof hdrs);
    db_hdr_field(&hdrs, 1 /* PATH */, "o", path);
    if (iface) db_hdr_field(&hdrs, 2 /* INTERFACE */, "s", iface);
    db_hdr_field(&hdrs, 3 /* MEMBER */, "s", member);
    if (dest) db_hdr_field(&hdrs, 6 /* DESTINATION */, "s", dest);
    if (body_sig && body_sig[0]) db_hdr_field(&hdrs, 8 /* SIGNATURE */, "g", body_sig);

    db_buf msg;
    memset(&msg, 0, sizeof msg);
    db_u8(&msg, 'l');               // little-endian
    db_u8(&msg, 1);                 // METHOD_CALL
    db_u8(&msg, 0);                 // flags
    db_u8(&msg, 1);                 // protocol version 1
    db_u32(&msg, (uint32_t)body_len);
    db_u32(&msg, serial);
    db_u32(&msg, (uint32_t)hdrs.len);
    if (msg.len + hdrs.len <= sizeof msg.buf) {
        memcpy(msg.buf + msg.len, hdrs.buf, hdrs.len);
        msg.len += hdrs.len;
    }
    db_pad(&msg, 8);
    if (body_len > 0 && msg.len + body_len <= sizeof msg.buf) {
        memcpy(msg.buf + msg.len, body, body_len);
        msg.len += body_len;
    }

    if (send_all(fd, msg.buf, msg.len) != 0) return -1;

    // Read messages until we see REPLY_SERIAL == serial (skipping signals like NameAcquired)
    for (int tries = 0; tries < 16; tries++) {
        uint8_t fix[16];
        if (recv_all(fd, fix, 16) != 0) return -1;
        uint8_t mtype = fix[1];
        uint32_t blen = rd_u32(fix + 4);
        uint32_t hlen = rd_u32(fix + 12);
        size_t hpad = (8 - (hlen % 8)) % 8;
        if (hlen > 8192 || blen > 16384) return -1;

        uint8_t *hbuf = (uint8_t *)malloc(hlen + hpad + 1);
        uint8_t *bbuf = blen ? (uint8_t *)malloc(blen + 1) : NULL;
        if (!hbuf || (blen && !bbuf)) { free(hbuf); free(bbuf); return -1; }
        if (recv_all(fd, hbuf, hlen + hpad) != 0 || (blen && recv_all(fd, bbuf, blen) != 0)) {
            free(hbuf); free(bbuf); return -1;
        }

        // Scan header fields for REPLY_SERIAL (code 5, 'u')
        uint32_t rser = 0;
        size_t off = 0;
        while (off + 4 <= hlen) {
            off = (off + 7) & ~(size_t)7;
            if (off + 3 > hlen) break;
            uint8_t code = hbuf[off++];
            uint8_t slen = hbuf[off++];
            if (off + slen + 1 > hlen) break;
            char stype = (char)hbuf[off];
            off += slen + 1;
            if (stype == 'u') {
                off = (off + 3) & ~(size_t)3;
                if (off + 4 > hlen) break;
                uint32_t v = rd_u32(hbuf + off);
                if (code == 5) rser = v;
                off += 4;
            } else if (stype == 's' || stype == 'o') {
                off = (off + 3) & ~(size_t)3;
                if (off + 4 > hlen) break;
                uint32_t n = rd_u32(hbuf + off);
                off += 4 + n + 1;
            } else if (stype == 'g') {
                if (off >= hlen) break;
                uint8_t n = hbuf[off++];
                off += n + 1;
            } else {
                break;
            }
        }

        int matched = ((mtype == 2 /* METHOD_RETURN */ || mtype == 3 /* ERROR */) && rser == serial);
        if (matched) {
            if (out_str && out_cap > 0) {
                out_str[0] = '\0';
                if (bbuf && blen >= 5) {
                    uint32_t sl = rd_u32(bbuf);
                    if (4 + sl <= blen) {
                        size_t cp = sl < out_cap - 1 ? sl : out_cap - 1;
                        memcpy(out_str, bbuf + 4, cp);
                        out_str[cp] = '\0';
                    }
                }
            }
            free(hbuf);
            free(bbuf);
            return (mtype == 2) ? 0 : 1;
        }
        free(hbuf);
        free(bbuf);
    }
    return -1;
}

int bt_hfp_connect_mac(const char *mac, bt_hfp_log_fn log_fn, void *ctx) {
    if (!is_mac(mac)) return -1;
    int fd = dbus_open();
    if (fd < 0) {
        hlog(log_fn, ctx, "bt-hfp: cannot connect to D-Bus system bus");
        return -1;
    }

    char reply[256] = {0};
    if (dbus_call(fd, 1, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                  "org.freedesktop.DBus", "Hello", NULL, NULL, 0, reply, sizeof reply) != 0) {
        hlog(log_fn, ctx, "bt-hfp: D-Bus Hello failed");
        close(fd);
        return -1;
    }

    // 1. AddDevice(s: mac, b: true) -> object path (e.g. /net/sf/nohands/hfpd/dev_XX_...)
    db_buf b1;
    memset(&b1, 0, sizeof b1);
    db_str(&b1, mac);
    db_u32(&b1, 1); // create = true

    char dev_path[256] = {0};
    int rc1 = dbus_call(fd, 2, "net.sf.nohands.hfpd", "/net/sf/nohands/hfpd",
                        "net.sf.nohands.hfpd.HandsFree", "AddDevice", "sb",
                        b1.buf, b1.len, dev_path, sizeof dev_path);
    if (rc1 != 0 || dev_path[0] != '/') {
        // Fallback deterministic path format used by hfpd
        char under[18];
        for (int i = 0; i < 17; i++) under[i] = (mac[i] == ':') ? '_' : (char)toupper((unsigned char)mac[i]);
        under[17] = '\0';
        snprintf(dev_path, sizeof dev_path, "/net/sf/nohands/hfpd/dev_%s", under);
        hlog(log_fn, ctx, "bt-hfp: AddDevice(%s) rc=%d (%s), trying %s", mac, rc1, reply, dev_path);
    } else {
        hlog(log_fn, ctx, "bt-hfp: AddDevice(%s) -> %s", mac, dev_path);
    }

    // 2. AudioGateway.Connect() on dev_path
    reply[0] = '\0';
    int rc2 = dbus_call(fd, 3, "net.sf.nohands.hfpd", dev_path,
                        "net.sf.nohands.hfpd.AudioGateway", "Connect", NULL,
                        NULL, 0, reply, sizeof reply);
    hlog(log_fn, ctx, "bt-hfp: AudioGateway.Connect(%s) -> rc=%d %s", mac, rc2, reply);
    close(fd);
    return (rc2 == 0) ? 0 : -1;
}
