#include "aap_hu.h"
#include "aap_proto.h"
#include "aap_tls.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// Frame flags
#define F_MIDDLE    0
#define F_FIRST     1
#define F_LAST      2
#define F_BULK      3
#define F_CONTROL   4
#define F_ENCRYPTED 8
#define MAX_PAYLOAD 0x4000

// Channels
#define CH_CONTROL  0
#define CH_INPUT    1
#define CH_SENSOR   2
#define CH_VIDEO    3
#define CH_MEDIA    4
#define CH_SPEECH   5
#define CH_SYSTEM   6
#define CH_MIC      7
#define CH_PLAYBACK 8

// Control messages
#define MSG_VERSION_REQ     0x0001
#define MSG_VERSION_RESP    0x0002
#define MSG_SSL_HANDSHAKE   0x0003
#define MSG_AUTH_COMPLETE   0x0004
#define MSG_SD_REQ          0x0005
#define MSG_SD_RESP         0x0006
#define MSG_CH_OPEN_REQ     0x0007
#define MSG_CH_OPEN_RESP    0x0008
#define MSG_PING_REQ        0x000B
#define MSG_PING_RESP       0x000C
#define MSG_NAV_FOCUS_REQ   0x000D
#define MSG_NAV_FOCUS_RESP  0x000E
#define MSG_SHUTDOWN_REQ    0x000F
#define MSG_SHUTDOWN_RESP   0x0010
#define MSG_VOICE_SESSION   0x0011
#define MSG_AUDIO_FOCUS_REQ 0x0012
#define MSG_AUDIO_FOCUS_RSP 0x0013

// AV messages
#define MSG_MEDIA_DATA      0x0000
#define MSG_MEDIA_CONFIG    0x0001
#define MSG_AV_SETUP_REQ    0x8000
#define MSG_AV_START        0x8001
#define MSG_AV_STOP         0x8002
#define MSG_AV_SETUP_RESP   0x8003
#define MSG_AV_ACK          0x8004
#define MSG_MIC_REQ         0x8005
#define MSG_MIC_RESP        0x8006
#define MSG_VID_FOCUS_REQ   0x8007
#define MSG_VID_FOCUS_IND   0x8008

// Input / Sensor
#define MSG_INPUT_REPORT    0x8001
#define MSG_KEY_BIND_REQ    0x8002
#define MSG_KEY_BIND_RESP   0x8003
#define MSG_SENSOR_REQ      0x8001
#define MSG_SENSOR_RESP     0x8002
#define MSG_SENSOR_BATCH    0x8003

#define SENSOR_NIGHT        10
#define SENSOR_DRIVING      13

static const int KEYCODES[] = {
    3, 4, 5, 6, 19, 20, 21, 22, 23, 66, 84, 85, 86, 87, 88, 126, 127, 219, 231,
    65536, 65537, 65538, 65540
};

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} reasm_buf;

struct aap_hu {
    aap_hu_config cfg;
    char pem_path[256];
    char connect_host[128];
    aap_hu_callbacks cb;

    int res_enum, res_w, res_h, margin_x, margin_y;
    volatile int stop;
    int listen_fd;
    int sock_fd;
    aap_tls *tls;
    int encrypted;
    int night;
    int sessions[16];
    uint64_t video_frames;

    pthread_mutex_t tx_mx;
    pthread_t th_main;
    pthread_t th_ping;
    int ping_running;
    volatile uint64_t last_rx_ms;
};

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
}

static void hlog(aap_hu *hu, const char *fmt, ...) {
    if (!hu->cb.on_log) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    hu->cb.on_log(hu->cb.ctx, buf);
}

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int read_exact(int fd, uint8_t *p, size_t n) {
    while (n > 0) {
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int send_frame_locked(aap_hu *hu, uint8_t ch, uint8_t flags,
                             const uint8_t *payload, size_t len, uint32_t total_len) {
    if (hu->sock_fd < 0) return -1;
    uint8_t hdr[8];
    size_t hlen = 4;
    hdr[0] = ch;
    hdr[1] = flags;
    hdr[2] = (uint8_t)(len >> 8);
    hdr[3] = (uint8_t)(len & 0xFF);
    if ((flags & 3) == F_FIRST) {
        hdr[4] = (uint8_t)(total_len >> 24);
        hdr[5] = (uint8_t)(total_len >> 16);
        hdr[6] = (uint8_t)(total_len >> 8);
        hdr[7] = (uint8_t)(total_len & 0xFF);
        hlen = 8;
    }
    if (write_all(hu->sock_fd, hdr, hlen) != 0) return -1;
    return write_all(hu->sock_fd, payload, len);
}

static int send_msg(aap_hu *hu, uint8_t ch, uint16_t msg_id,
                    const uint8_t *body, size_t body_len, int control, int plain) {
    pthread_mutex_lock(&hu->tx_mx);
    int rc = -1;
    if (hu->sock_fd < 0) { pthread_mutex_unlock(&hu->tx_mx); return -1; }

    size_t mlen = 2 + body_len;
    uint8_t *msg = (uint8_t *)malloc(mlen);
    if (!msg) { pthread_mutex_unlock(&hu->tx_mx); return -1; }
    msg[0] = (uint8_t)(msg_id >> 8);
    msg[1] = (uint8_t)(msg_id & 0xFF);
    if (body_len > 0) memcpy(msg + 2, body, body_len);

    if (plain || !hu->encrypted || !hu->tls) {
        rc = send_frame_locked(hu, ch, (uint8_t)(F_BULK | (control ? F_CONTROL : 0)), msg, mlen, (uint32_t)mlen);
    } else {
        uint8_t base = (uint8_t)(F_ENCRYPTED | (control ? F_CONTROL : 0));
        uint8_t *enc = (uint8_t *)malloc(MAX_PAYLOAD + 2048);
        if (enc) {
            size_t off = 0;
            rc = 0;
            while (off < mlen) {
                size_t chunk = mlen - off;
                if (chunk > MAX_PAYLOAD) chunk = MAX_PAYLOAD;
                uint8_t ft = (mlen <= MAX_PAYLOAD) ? F_BULK :
                             (off == 0) ? F_FIRST :
                             (off + chunk >= mlen) ? F_LAST : F_MIDDLE;
                size_t elen = 0;
                if (aap_tls_wrap(hu->tls, msg + off, chunk, enc, MAX_PAYLOAD + 2048, &elen) != 0) {
                    rc = -1;
                    break;
                }
                if (send_frame_locked(hu, ch, (uint8_t)(base | ft), enc, elen, (uint32_t)mlen) != 0) {
                    rc = -1;
                    break;
                }
                off += chunk;
            }
            free(enc);
        }
    }
    free(msg);
    pthread_mutex_unlock(&hu->tx_mx);
    return rc;
}

static void send_pb(aap_hu *hu, uint8_t ch, uint16_t msg_id, const pb_buf *pb, int control, int plain) {
    send_msg(hu, ch, msg_id, pb->buf, pb->len, control, plain);
}

static void send_service_discovery(aap_hu *hu) {
    pb_buf sd; pb_init(&sd);

    // 1. Sensor service
    {
        pb_buf svc, sens, s1, s2;
        pb_init(&svc); pb_init(&sens); pb_init(&s1); pb_init(&s2);
        pb_int(&s1, 1, SENSOR_DRIVING);
        pb_int(&s2, 1, SENSOR_NIGHT);
        pb_msg(&sens, 1, &s1);
        pb_msg(&sens, 1, &s2);
        pb_int(&svc, 1, CH_SENSOR);
        pb_msg(&svc, 2, &sens);
        pb_msg(&sd, 1, &svc);
        pb_free(&s1); pb_free(&s2); pb_free(&sens); pb_free(&svc);
    }

    // 2. Video sink service
    {
        pb_buf svc, sink, vcfg;
        pb_init(&svc); pb_init(&sink); pb_init(&vcfg);
        pb_int(&vcfg, 1, hu->res_enum);
        pb_int(&vcfg, 2, hu->cfg.fps >= 60 ? 1 : 2);
        pb_int(&vcfg, 3, hu->margin_x);
        pb_int(&vcfg, 4, hu->margin_y);
        pb_int(&vcfg, 5, hu->cfg.dpi > 0 ? hu->cfg.dpi : 160);
        pb_int(&sink, 1, 3); // H.264
        pb_msg(&sink, 4, &vcfg);
        pb_bool(&sink, 5, 1);
        pb_int(&svc, 1, CH_VIDEO);
        pb_msg(&svc, 3, &sink);
        pb_msg(&sd, 1, &svc);
        pb_free(&vcfg); pb_free(&sink); pb_free(&svc);
    }

    // 3. Audio sink services (media 48k stereo, speech 16k mono, system 16k mono)
    const int a_ch[3]   = { CH_MEDIA, CH_SPEECH, CH_SYSTEM };
    const int a_st[3]   = { 3, 1, 2 };
    const int a_rate[3] = { 48000, 16000, 16000 };
    const int a_nch[3]  = { 2, 1, 1 };
    for (int i = 0; i < 3; i++) {
        pb_buf svc, sink, acfg;
        pb_init(&svc); pb_init(&sink); pb_init(&acfg);
        pb_int(&acfg, 1, a_rate[i]);
        pb_int(&acfg, 2, 16);
        pb_int(&acfg, 3, a_nch[i]);
        pb_int(&sink, 1, 1); // PCM
        pb_int(&sink, 2, a_st[i]);
        pb_msg(&sink, 3, &acfg);
        pb_bool(&sink, 5, 1);
        pb_int(&svc, 1, a_ch[i]);
        pb_msg(&svc, 3, &sink);
        pb_msg(&sd, 1, &svc);
        pb_free(&acfg); pb_free(&sink); pb_free(&svc);
    }

    // 4. Mic source service (required by Android Auto!)
    {
        pb_buf svc, src, mcfg;
        pb_init(&svc); pb_init(&src); pb_init(&mcfg);
        pb_int(&mcfg, 1, 16000);
        pb_int(&mcfg, 2, 16);
        pb_int(&mcfg, 3, 1);
        pb_int(&src, 1, 1); // PCM
        pb_msg(&src, 2, &mcfg);
        pb_bool(&src, 3, 1);
        pb_int(&svc, 1, CH_MIC);
        pb_msg(&svc, 5, &src);
        pb_msg(&sd, 1, &svc);
        pb_free(&mcfg); pb_free(&src); pb_free(&svc);
    }

    // 5. Input source service (touchscreen + keycodes)
    {
        pb_buf svc, inp, ts;
        pb_init(&svc); pb_init(&inp); pb_init(&ts);
        for (size_t i = 0; i < sizeof(KEYCODES) / sizeof(KEYCODES[0]); i++) {
            pb_int(&inp, 1, KEYCODES[i]);
        }
        pb_int(&ts, 1, hu->cfg.width);
        pb_int(&ts, 2, hu->cfg.height);
        pb_msg(&inp, 2, &ts);
        pb_int(&svc, 1, CH_INPUT);
        pb_msg(&svc, 4, &inp);
        pb_msg(&sd, 1, &svc);
        pb_free(&ts); pb_free(&inp); pb_free(&svc);
    }

    // 5. Playback status service
    {
        pb_buf svc; pb_init(&svc);
        pb_int(&svc, 1, CH_PLAYBACK);
        pb_bytes(&svc, 9, "", 0);
        pb_msg(&sd, 1, &svc);
        pb_free(&svc);
    }

    pb_str(&sd, 2, "AA2CP Bridge");
    pb_str(&sd, 3, "FixedItLabs");
    pb_str(&sd, 4, "2026");
    pb_str(&sd, 5, "0001");
    pb_bool(&sd, 6, hu->cfg.rhd ? 1 : 0);
    pb_str(&sd, 7, "AA2CP");
    pb_str(&sd, 8, "AA2CP Bridge HU");
    pb_str(&sd, 9, "1");
    pb_str(&sd, 10, "1.0");
    pb_bool(&sd, 11, 1);
    pb_bool(&sd, 12, 0);

    hlog(hu, "aap: sending SERVICE_DISCOVERY_RESPONSE (%zu bytes)", sd.len);
    send_pb(hu, CH_CONTROL, MSG_SD_RESP, &sd, 0, 0);
    pb_free(&sd);
}

static void send_av_setup_resp(aap_hu *hu, uint8_t ch) {
    pb_buf b; pb_init(&b);
    pb_int(&b, 1, 2); // STATUS_READY
    pb_int(&b, 2, 1); // max_unacked
    pb_int(&b, 3, 0); // config index 0
    send_pb(hu, ch, MSG_AV_SETUP_RESP, &b, 0, 0);
    pb_free(&b);
}

static void send_av_ack(aap_hu *hu, uint8_t ch) {
    pb_buf b; pb_init(&b);
    pb_int(&b, 1, hu->sessions[ch & 15]);
    pb_int(&b, 2, 1);
    send_pb(hu, ch, MSG_AV_ACK, &b, 0, 0);
    pb_free(&b);
}

static void send_video_focus(aap_hu *hu) {
    pb_buf b; pb_init(&b);
    pb_int(&b, 1, 1); // VIDEO_FOCUS_PROJECTED
    pb_bool(&b, 2, 0);
    send_pb(hu, CH_VIDEO, MSG_VID_FOCUS_IND, &b, 0, 0);
    pb_free(&b);
}

static void *ping_thread(void *arg) {
    aap_hu *hu = (aap_hu *)arg;
    while (!hu->stop && hu->ping_running) {
        sleep(5);
        if (hu->stop || !hu->ping_running) break;
        if (monotonic_ms() - hu->last_rx_ms > 15000ULL) {
            hlog(hu, "aap: phone silent >15s, dropping session");
            if (hu->sock_fd >= 0) shutdown(hu->sock_fd, SHUT_RDWR);
            break;
        }
        pb_buf p; pb_init(&p);
        pb_uint(&p, 1, monotonic_us());
        send_pb(hu, CH_CONTROL, MSG_PING_REQ, &p, 0, 1);
        pb_free(&p);
    }
    return NULL;
}

static int handle_message(aap_hu *hu, uint8_t ch, uint16_t id, const uint8_t *body, size_t blen) {
    if (id == MSG_CH_OPEN_REQ) {
        hlog(hu, "aap: channel %u open request -> OK", ch);
        pb_buf r; pb_init(&r);
        pb_int(&r, 1, 0);
        send_pb(hu, ch, MSG_CH_OPEN_RESP, &r, 1, 0);
        pb_free(&r);
        return 0;
    }

    if (ch == CH_CONTROL) {
        switch (id) {
            case MSG_VERSION_RESP: {
                uint16_t maj = blen >= 2 ? (uint16_t)((body[0] << 8) | body[1]) : 0;
                uint16_t min = blen >= 4 ? (uint16_t)((body[2] << 8) | body[3]) : 0;
                uint16_t st  = blen >= 6 ? (uint16_t)((body[4] << 8) | body[5]) : 0xFFFF;
                hlog(hu, "aap: VERSION_RESPONSE %u.%u status=%u", maj, min, st);
                if (st != 0) return -1;
                hu->tls = aap_tls_create(hu->pem_path);
                if (!hu->tls) { hlog(hu, "aap: failed to create mbedTLS ctx from %s", hu->pem_path); return -1; }
                uint8_t out[8192]; size_t olen = 0;
                int tr = aap_tls_handshake_step(hu->tls, NULL, 0, out, sizeof out, &olen);
                if (tr < 0) return -1;
                if (olen > 0) send_msg(hu, CH_CONTROL, MSG_SSL_HANDSHAKE, out, olen, 0, 1);
                return 0;
            }
            case MSG_SSL_HANDSHAKE: {
                if (!hu->tls) return -1;
                uint8_t out[16384]; size_t olen = 0;
                int tr = aap_tls_handshake_step(hu->tls, body, blen, out, sizeof out, &olen);
                if (olen > 0) send_msg(hu, CH_CONTROL, MSG_SSL_HANDSHAKE, out, olen, 0, 1);
                if (tr < 0) { hlog(hu, "aap: TLS handshake failed"); return -1; }
                if (tr == 1 && !hu->encrypted) {
                    hlog(hu, "aap: === TLS UP (%s) — phone accepted head-unit cert! ===", aap_tls_ciphersuite(hu->tls));
                    pb_buf ac; pb_init(&ac);
                    pb_int(&ac, 1, 0);
                    send_pb(hu, CH_CONTROL, MSG_AUTH_COMPLETE, &ac, 0, 1);
                    pb_free(&ac);
                    hu->encrypted = 1;
                    hu->ping_running = 1;
                    pthread_create(&hu->th_ping, NULL, ping_thread, hu);
                    if (hu->cb.on_connected) hu->cb.on_connected(hu->cb.ctx, 1);
                }
                return 0;
            }
            case MSG_SD_REQ:
                hlog(hu, "aap: SERVICE_DISCOVERY_REQUEST -> sending BYD %dx%d RHD profile", hu->cfg.width, hu->cfg.height);
                send_service_discovery(hu);
                return 0;
            case MSG_PING_REQ: {
                uint64_t ts = 0;
                pb_get_varint(body, blen, 1, &ts);
                pb_buf r; pb_init(&r);
                pb_uint(&r, 1, ts);
                send_pb(hu, CH_CONTROL, MSG_PING_RESP, &r, 0, 1);
                pb_free(&r);
                return 0;
            }
            case MSG_AUDIO_FOCUS_REQ: {
                uint64_t t = 0;
                pb_get_varint(body, blen, 1, &t);
                int state = (t == 4) ? 3 : 1; // RELEASE -> LOSS, GAIN/TRANSIENT -> GAIN
                hlog(hu, "aap: AUDIO_FOCUS_REQUEST type=%llu -> state=%d", (unsigned long long)t, state);
                pb_buf r; pb_init(&r);
                pb_int(&r, 1, state);
                send_pb(hu, CH_CONTROL, MSG_AUDIO_FOCUS_RSP, &r, 0, 0);
                pb_free(&r);
                return 0;
            }
            case MSG_NAV_FOCUS_REQ: {
                pb_buf r; pb_init(&r);
                pb_int(&r, 1, 2);
                send_pb(hu, CH_CONTROL, MSG_NAV_FOCUS_RESP, &r, 0, 0);
                pb_free(&r);
                return 0;
            }
            case MSG_SHUTDOWN_REQ: {
                hlog(hu, "aap: SHUTDOWN_REQUEST from phone");
                pb_buf r; pb_init(&r);
                send_pb(hu, CH_CONTROL, MSG_SHUTDOWN_RESP, &r, 0, 0);
                pb_free(&r);
                return -1;
            }
            default:
                hlog(hu, "aap: ctrl msg 0x%04x (%zu B) ignored", id, blen);
                return 0;
        }
    }

    if (ch == CH_VIDEO) {
        switch (id) {
            case MSG_AV_SETUP_REQ:
                hlog(hu, "aap: VIDEO setup -> READY + FOCUS_PROJECTED");
                send_av_setup_resp(hu, CH_VIDEO);
                send_video_focus(hu);
                return 0;
            case MSG_AV_START: {
                uint64_t sid = 0;
                pb_get_varint(body, blen, 1, &sid);
                hu->sessions[CH_VIDEO] = (int)sid;
                hlog(hu, "aap: VIDEO start (session=%d)", (int)sid);
                return 0;
            }
            case MSG_VID_FOCUS_REQ:
                send_video_focus(hu);
                return 0;
            case MSG_MEDIA_CONFIG:
                hlog(hu, "aap: VIDEO SPS/PPS codec config (%zu bytes)", blen);
                if (hu->cb.on_video && blen > 0) hu->cb.on_video(hu->cb.ctx, body, blen, 1);
                send_av_ack(hu, CH_VIDEO);
                return 0;
            case MSG_MEDIA_DATA:
                if (blen > 8 && hu->cb.on_video) {
                    hu->cb.on_video(hu->cb.ctx, body + 8, blen - 8, 0);
                    hu->video_frames++;
                    if (hu->video_frames == 1 || hu->video_frames % 150 == 0) {
                        hlog(hu, "aap: video frame #%llu (%zu bytes)", (unsigned long long)hu->video_frames, blen - 8);
                    }
                }
                send_av_ack(hu, CH_VIDEO);
                return 0;
            default:
                hlog(hu, "aap: ctrl msg 0x%04x (%zu B) ignored", id, blen);
                return 0;
        }
    }

    if (ch == CH_MEDIA || ch == CH_SPEECH || ch == CH_SYSTEM) {
        const char *cname = (ch == CH_MEDIA) ? "MEDIA" : (ch == CH_SPEECH) ? "SPEECH" : "SYSTEM";
        if (id == MSG_AV_SETUP_REQ) {
            hlog(hu, "aap: %s setup -> READY", cname);
            send_av_setup_resp(hu, ch);
        } else if (id == MSG_AV_START) {
            uint64_t sid = 0; pb_get_varint(body, blen, 1, &sid);
            hu->sessions[ch] = (int)sid;
            hlog(hu, "aap: %s start (session=%d)", cname, (int)sid);
        } else if (id == 0x8002 /* MSG_AV_STOP */) {
            hlog(hu, "aap: %s stop", cname);
        } else if (id == MSG_MEDIA_DATA) {
            if (blen > 8 && hu->cb.on_audio) {
                int atype = (ch == CH_MEDIA) ? 0 : (ch == CH_SPEECH) ? 1 : 2;
                hu->cb.on_audio(hu->cb.ctx, atype, body + 8, blen - 8);
            }
            send_av_ack(hu, ch);
        } else if (id == MSG_MEDIA_CONFIG) {
            send_av_ack(hu, ch);
        }
        return 0;
    }

    if (ch == CH_MIC) {
        if (id == MSG_AV_SETUP_REQ) {
            send_av_setup_resp(hu, CH_MIC);
        } else if (id == MSG_MIC_REQ) {
            uint64_t open = 0; pb_get_varint(body, blen, 1, &open);
            hlog(hu, "aap: MIC_REQUEST open=%d", open ? 1 : 0);
            pb_buf r; pb_init(&r);
            pb_int(&r, 1, 0);
            pb_int(&r, 2, open ? 1 : 0);
            send_pb(hu, CH_MIC, MSG_MIC_RESP, &r, 0, 0);
            pb_free(&r);
            if (hu->cb.on_mic) hu->cb.on_mic(hu->cb.ctx, open ? 1 : 0);
        }
        return 0;
    }

    if (ch == CH_INPUT && id == MSG_KEY_BIND_REQ) {
        pb_buf r; pb_init(&r); pb_int(&r, 1, 0);
        send_pb(hu, CH_INPUT, MSG_KEY_BIND_RESP, &r, 0, 0);
        pb_free(&r);
        return 0;
    }

    if (ch == CH_SENSOR && id == MSG_SENSOR_REQ) {
        uint64_t stype = 0; pb_get_varint(body, blen, 1, &stype);
        pb_buf r; pb_init(&r); pb_int(&r, 1, 0);
        send_pb(hu, CH_SENSOR, MSG_SENSOR_RESP, &r, 0, 0);
        pb_free(&r);
        if (stype == SENSOR_DRIVING) {
            pb_buf b, sub; pb_init(&b); pb_init(&sub);
            pb_int(&sub, 1, 0); // unrestricted
            pb_msg(&b, 13, &sub);
            send_pb(hu, CH_SENSOR, MSG_SENSOR_BATCH, &b, 0, 0);
            pb_free(&sub); pb_free(&b);
        } else if (stype == SENSOR_NIGHT) {
            aap_hu_set_night(hu, hu->night);
        }
        return 0;
    }

    return 0;
}

static void run_session(aap_hu *hu, int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval tv = { 15, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    pthread_mutex_lock(&hu->tx_mx);
    hu->sock_fd = fd;
    hu->encrypted = 0;
    hu->video_frames = 0;
    memset(hu->sessions, 0, sizeof hu->sessions);
    pthread_mutex_unlock(&hu->tx_mx);

    hu->last_rx_ms = monotonic_ms();
    uint8_t ver[4] = { 0, 1, 0, 1 };
    send_msg(hu, CH_CONTROL, MSG_VERSION_REQ, ver, 4, 0, 1);

    reasm_buf reasm[16];
    memset(reasm, 0, sizeof reasm);

    uint8_t *frame_buf = (uint8_t *)malloc(65536);
    uint8_t *plain_buf = (uint8_t *)malloc(65536);
    if (!frame_buf || !plain_buf) {
        free(frame_buf);
        free(plain_buf);
        close(fd);
        return;
    }

    while (!hu->stop) {
        uint8_t hdr[4];
        if (read_exact(fd, hdr, 4) != 0) {
            hlog(hu, "aap: read_exact(hdr) ended (errno=%d)", errno);
            break;
        }
        uint8_t ch = hdr[0];
        uint8_t flags = hdr[1];
        size_t fsize = ((size_t)hdr[2] << 8) | hdr[3];
        uint32_t total = (uint32_t)fsize;
        if ((flags & 3) == F_FIRST) {
            uint8_t tbuf[4];
            if (read_exact(fd, tbuf, 4) != 0) break;
            total = ((uint32_t)tbuf[0] << 24) | ((uint32_t)tbuf[1] << 16) | ((uint32_t)tbuf[2] << 8) | tbuf[3];
            (void)total;
        }
        if (fsize > 65536 || read_exact(fd, frame_buf, fsize) != 0) break;
        hu->last_rx_ms = monotonic_ms();

        const uint8_t *pay = frame_buf;
        size_t plen = fsize;
        if (flags & F_ENCRYPTED) {
            if (!hu->tls) break;
            size_t out_n = 0;
            if (aap_tls_unwrap(hu->tls, frame_buf, fsize, plain_buf, 65536, &out_n) != 0) {
                hlog(hu, "aap: TLS unwrap failed");
                break;
            }
            pay = plain_buf;
            plen = out_n;
        }

        const uint8_t *msg = pay;
        size_t mlen = plen;
        uint8_t ftype = flags & 3;
        if (ftype != F_BULK) {
            reasm_buf *rb = &reasm[ch & 15];
            if (ftype == F_FIRST) rb->len = 0;
            // Cap reassembly buffer at 2 MiB to prevent OOM DoS from malformed frames
            if (rb->len + plen > (2U * 1024U * 1024U)) {
                hlog(hu, "aap: reassembly limit exceeded on ch %u, dropping session", ch);
                break;
            }
            if (rb->len + plen > rb->cap) {
                size_t nc = rb->cap ? rb->cap * 2 : 65536;
                while (nc < rb->len + plen) nc *= 2;
                uint8_t *nb = (uint8_t *)realloc(rb->buf, nc);
                if (!nb) break;
                rb->buf = nb; rb->cap = nc;
            }
            memcpy(rb->buf + rb->len, pay, plen);
            rb->len += plen;
            if (ftype != F_LAST) continue;
            msg = rb->buf;
            mlen = rb->len;
        }

        if (mlen >= 2) {
            uint16_t id = (uint16_t)((msg[0] << 8) | msg[1]);
            if (handle_message(hu, ch, id, msg + 2, mlen - 2) != 0) break;
        }
        if (ftype == F_LAST) reasm[ch & 15].len = 0;
    }

    free(frame_buf);
    free(plain_buf);
    for (int i = 0; i < 16; i++) free(reasm[i].buf);

    if (hu->ping_running) {
        hu->ping_running = 0;
        pthread_join(hu->th_ping, NULL);
    }

    pthread_mutex_lock(&hu->tx_mx);
    close(fd);
    hu->sock_fd = -1;
    hu->encrypted = 0;
    if (hu->tls) { aap_tls_destroy(hu->tls); hu->tls = NULL; }
    pthread_mutex_unlock(&hu->tx_mx);

    if (hu->cb.on_connected) hu->cb.on_connected(hu->cb.ctx, 0);
    hlog(hu, "aap: session closed (%llu video frames)", (unsigned long long)hu->video_frames);
}

static void *hu_main_thread(void *arg) {
    aap_hu *hu = (aap_hu *)arg;
    uint16_t port = hu->cfg.port ? hu->cfg.port : 5277;

    if (hu->connect_host[0]) {
        // Outbound connect mode (for Android Auto Developer Head Unit Server)
        while (!hu->stop) {
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) { sleep(2); continue; }
            struct sockaddr_in a; memset(&a, 0, sizeof a);
            a.sin_family = AF_INET; a.sin_port = htons(port);
            inet_pton(AF_INET, hu->connect_host, &a.sin_addr);
            if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) {
                hlog(hu, "aap: connected outbound to %s:%u", hu->connect_host, port);
                run_session(hu, fd);
            } else {
                close(fd);
            }
            if (!hu->stop) sleep(2);
        }
        return NULL;
    }

    // Listen mode (Wireless Android Auto over dongle Wi-Fi AP)
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { hlog(hu, "aap: socket() failed"); return NULL; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons(port);
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(lfd, 4) != 0) {
        hlog(hu, "aap: bind/listen :%u failed (errno=%d)", port, errno);
        close(lfd);
        return NULL;
    }
    hu->listen_fd = lfd;
    hlog(hu, "aap: listening for Wireless Android Auto on 0.0.0.0:%u", port);

    while (!hu->stop) {
        struct sockaddr_in peer; socklen_t pl = sizeof peer;
        int cfd = accept(lfd, (struct sockaddr *)&peer, &pl);
        if (cfd < 0) {
            if (hu->stop) break;
            usleep(100000);
            continue;
        }
        char ip[32];
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
        hlog(hu, "aap: === PHONE CONNECTED from %s:%u ===", ip, ntohs(peer.sin_port));
        run_session(hu, cfd);
    }
    close(lfd);
    hu->listen_fd = -1;
    return NULL;
}

aap_hu *aap_hu_start(const aap_hu_config *cfg, const aap_hu_callbacks *cb) {
    aap_hu *hu = (aap_hu *)calloc(1, sizeof *hu);
    if (!hu) return NULL;
    hu->cfg = *cfg;
    if (cfg->pem_path) snprintf(hu->pem_path, sizeof hu->pem_path, "%s", cfg->pem_path);
    if (cfg->connect_host) snprintf(hu->connect_host, sizeof hu->connect_host, "%s", cfg->connect_host);
    hu->cb = *cb;
    hu->listen_fd = -1;
    hu->sock_fd = -1;
    pthread_mutex_init(&hu->tx_mx, NULL);

    if (hu->cfg.width <= 800 && hu->cfg.height <= 480) {
        hu->res_enum = 1; hu->res_w = 800; hu->res_h = 480;
    } else if (hu->cfg.width <= 1280 && hu->cfg.height <= 720) {
        hu->res_enum = 2; hu->res_w = 1280; hu->res_h = 720;
    } else {
        hu->res_enum = 3; hu->res_w = 1920; hu->res_h = 1080;
    }
    hu->margin_x = hu->res_w > hu->cfg.width ? hu->res_w - hu->cfg.width : 0;
    hu->margin_y = hu->res_h > hu->cfg.height ? hu->res_h - hu->cfg.height : 0;

    pthread_create(&hu->th_main, NULL, hu_main_thread, hu);
    return hu;
}

void aap_hu_stop(aap_hu *hu) {
    if (!hu) return;
    hu->stop = 1;
    if (hu->listen_fd >= 0) shutdown(hu->listen_fd, SHUT_RDWR);
    pthread_mutex_lock(&hu->tx_mx);
    if (hu->sock_fd >= 0) shutdown(hu->sock_fd, SHUT_RDWR);
    pthread_mutex_unlock(&hu->tx_mx);
    pthread_join(hu->th_main, NULL);
    pthread_mutex_destroy(&hu->tx_mx);
    free(hu);
}

void aap_hu_touch(aap_hu *hu, int x, int y, int action) {
    if (!hu || !hu->encrypted) return;
    if (x < 0) x = 0; if (x >= hu->cfg.width) x = hu->cfg.width - 1;
    if (y < 0) y = 0; if (y >= hu->cfg.height) y = hu->cfg.height - 1;
    pb_buf rep, te, ptr;
    pb_init(&rep); pb_init(&te); pb_init(&ptr);
    pb_int(&ptr, 1, x);
    pb_int(&ptr, 2, y);
    pb_int(&ptr, 3, 0);
    pb_msg(&te, 1, &ptr);
    pb_int(&te, 2, 0);
    pb_int(&te, 3, action);
    pb_uint(&rep, 1, monotonic_us());
    pb_msg(&rep, 3, &te);
    send_pb(hu, CH_INPUT, MSG_INPUT_REPORT, &rep, 0, 0);
    pb_free(&ptr); pb_free(&te); pb_free(&rep);
}

void aap_hu_key(aap_hu *hu, int keycode, int down) {
    if (!hu || !hu->encrypted) return;
    pb_buf rep, ke, k;
    pb_init(&rep); pb_init(&ke); pb_init(&k);
    pb_int(&k, 1, keycode);
    pb_bool(&k, 2, down);
    pb_int(&k, 3, 0);
    pb_bool(&k, 4, 0);
    pb_msg(&ke, 1, &k);
    pb_uint(&rep, 1, monotonic_us());
    pb_msg(&rep, 4, &ke);
    send_pb(hu, CH_INPUT, MSG_INPUT_REPORT, &rep, 0, 0);
    pb_free(&k); pb_free(&ke); pb_free(&rep);
}

void aap_hu_mic_push(aap_hu *hu, const uint8_t *pcm16k, size_t len) {
    if (!hu || !hu->encrypted || !pcm16k || len == 0 || len > 8192) return;
    uint8_t buf[8 + 8192];
    uint64_t ts = monotonic_us();
    for (int i = 0; i < 8; i++) buf[i] = (uint8_t)(ts >> (56 - 8 * i));
    memcpy(buf + 8, pcm16k, len);
    send_msg(hu, CH_MIC, MSG_MEDIA_DATA, buf, 8 + len, 0, 0);
}

void aap_hu_request_keyframe(aap_hu *hu) {
    if (!hu || !hu->encrypted) return;
    // Toggle VIDEO_FOCUS NATIVE (2) -> PROJECTED (1) to force Android Auto to emit a fresh IDR keyframe!
    pb_buf b1; pb_init(&b1);
    pb_int(&b1, 1, 2); // VIDEO_FOCUS_NATIVE
    pb_bool(&b1, 2, 1);
    send_pb(hu, CH_VIDEO, MSG_VID_FOCUS_IND, &b1, 0, 0);
    pb_free(&b1);

    usleep(80000);

    pb_buf b2; pb_init(&b2);
    pb_int(&b2, 1, 1); // VIDEO_FOCUS_PROJECTED
    pb_bool(&b2, 2, 1);
    send_pb(hu, CH_VIDEO, MSG_VID_FOCUS_IND, &b2, 0, 0);
    pb_free(&b2);
}

void aap_hu_set_night(aap_hu *hu, int on) {
    if (!hu) return;
    hu->night = on ? 1 : 0;
    if (!hu->encrypted) return;
    pb_buf b, sub; pb_init(&b); pb_init(&sub);
    pb_bool(&sub, 1, hu->night);
    pb_msg(&b, 10, &sub);
    send_pb(hu, CH_SENSOR, MSG_SENSOR_BATCH, &b, 0, 0);
    pb_free(&sub); pb_free(&b);
}
