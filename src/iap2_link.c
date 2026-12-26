#include "iap2_link.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IAP2_LINK_HDR 9
#define IAP2_CTRL_SYN 0x80
#define IAP2_CTRL_ACK 0x40
#define IAP2_CTRL_RST 0x10

#define IAP2_SESSION_CTRL 1

#define MSG_START_IDPS       0x1D00
#define MSG_ID_INFO          0x1D01
#define MSG_ID_ACCEPTED      0x1D02
#define MSG_ID_REJECTED      0x1D03
#define MSG_REQ_AUTH_CERT    0xAA00
#define MSG_AUTH_CERT        0xAA01
#define MSG_REQ_AUTH_CHALL   0xAA02
#define MSG_AUTH_CHALL_RESP  0xAA03
#define MSG_AUTH_FAILED      0xAA04
#define MSG_AUTH_SUCCEEDED   0xAA05

static const uint8_t IAP2_DETECT[6] = { 0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10 };
static const uint8_t IAP2_CHALLENGE[20] = {
    1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20
};

struct iap2_pending {
    uint8_t session;
    uint8_t *payload;
    size_t len;
    char label[64];
    struct iap2_pending *next;
};

struct iap2_link {
    char tag[32];
    iap2_send_fn send_fn;
    iap2_ready_fn ready_fn;
    iap2_log_fn log_fn;
    void *ctx;

    uint8_t rxbuf[65536];
    size_t rxlen;
    int detect_state;

    int our_syn_sent;
    int established;
    int use_syn_ack;
    int re_syns;
    uint8_t send_seq;
    uint8_t last_sent_seq;
    uint8_t ack_num;

    uint8_t car_params[512];
    size_t car_params_len;

    uint8_t *outstanding;
    size_t outstanding_len;
    uint8_t outstanding_seq;
    char outstanding_label[64];
    uint64_t outstanding_sent_ms;
    int retransmits;

    struct iap2_pending *q_head, *q_tail;

    int started_idps;
    int accepted_id;
    int requested_cert;
    int sent_challenge;
    int auth_done;
};

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void ilog(iap2_link *l, const char *fmt, ...) {
    if (!l->log_fn) return;
    char buf[384];
    int p = snprintf(buf, sizeof buf, "[%s] ", l->tag);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + p, sizeof buf - (size_t)p, fmt, ap);
    va_end(ap);
    l->log_fn(l->ctx, buf);
}

static uint8_t *build_link_pkt(uint8_t ctrl, uint8_t seq, uint8_t ack, uint8_t sess,
                               const uint8_t *payload, size_t plen, size_t *out_len) {
    size_t total = IAP2_LINK_HDR + (plen ? plen + 1 : 0);
    uint8_t *pkt = (uint8_t *)malloc(total);
    if (!pkt) return NULL;
    pkt[0] = 0xFF;
    pkt[1] = 0x5A;
    pkt[2] = (uint8_t)(total >> 8);
    pkt[3] = (uint8_t)(total & 0xFF);
    pkt[4] = ctrl;
    pkt[5] = seq;
    pkt[6] = ack;
    pkt[7] = sess;
    uint32_t hs = 0;
    for (int i = 0; i < 8; i++) hs += pkt[i];
    pkt[8] = (uint8_t)((0x100 - (hs & 0xFF)) & 0xFF);
    if (plen > 0) {
        memcpy(pkt + IAP2_LINK_HDR, payload, plen);
        uint32_t ps = 0;
        for (size_t i = 0; i < plen; i++) ps += payload[i];
        pkt[IAP2_LINK_HDR + plen] = (uint8_t)((0x100 - (ps & 0xFF)) & 0xFF);
    }
    *out_len = total;
    return pkt;
}

static void clear_outstanding(iap2_link *l) {
    free(l->outstanding);
    l->outstanding = NULL;
    l->outstanding_len = 0;
    l->outstanding_label[0] = 0;
    l->retransmits = 0;
}

static void clear_queue(iap2_link *l) {
    while (l->q_head) {
        struct iap2_pending *n = l->q_head->next;
        free(l->q_head->payload);
        free(l->q_head);
        l->q_head = n;
    }
    l->q_tail = NULL;
}

static void pump_queue(iap2_link *l) {
    if (l->outstanding || !l->q_head) return;
    struct iap2_pending *item = l->q_head;
    l->q_head = item->next;
    if (!l->q_head) l->q_tail = NULL;

    uint8_t seq = l->send_seq;
    size_t plen = 0;
    uint8_t *pkt = build_link_pkt(IAP2_CTRL_ACK, seq, l->ack_num, item->session,
                                  item->payload, item->len, &plen);
    if (pkt) {
        l->outstanding = pkt;
        l->outstanding_len = plen;
        l->outstanding_seq = seq;
        snprintf(l->outstanding_label, sizeof l->outstanding_label, "%s", item->label);
        l->last_sent_seq = seq;
        l->send_seq = (uint8_t)((l->send_seq + 1) & 0xFF);
        l->retransmits = 0;
        l->outstanding_sent_ms = now_ms();
        l->send_fn(l->ctx, pkt, plen, item->label);
    }
    free(item->payload);
    free(item);
}

static void enqueue_ctrl(iap2_link *l, uint16_t msg_id, const uint8_t *param_data,
                         size_t param_len, uint16_t param_id, const char *label) {
    size_t total = 6 + (param_data ? (4 + param_len) : 0);
    uint8_t *body = (uint8_t *)malloc(total);
    if (!body) return;
    body[0] = 0x40;
    body[1] = 0x40;
    body[2] = (uint8_t)(total >> 8);
    body[3] = (uint8_t)(total & 0xFF);
    body[4] = (uint8_t)(msg_id >> 8);
    body[5] = (uint8_t)(msg_id & 0xFF);
    if (param_data) {
        size_t ptotal = 4 + param_len;
        body[6] = (uint8_t)(ptotal >> 8);
        body[7] = (uint8_t)(ptotal & 0xFF);
        body[8] = (uint8_t)(param_id >> 8);
        body[9] = (uint8_t)(param_id & 0xFF);
        memcpy(body + 10, param_data, param_len);
    }
    struct iap2_pending *p = (struct iap2_pending *)calloc(1, sizeof *p);
    if (!p) { free(body); return; }
    p->session = IAP2_SESSION_CTRL;
    p->payload = body;
    p->len = total;
    snprintf(p->label, sizeof p->label, "%s", label);
    if (l->q_tail) l->q_tail->next = p;
    else l->q_head = p;
    l->q_tail = p;
    pump_queue(l);
}

static void send_syn_ack(iap2_link *l) {
    l->last_sent_seq = 0;
    size_t len = 0;
    uint8_t *pkt = build_link_pkt(IAP2_CTRL_SYN | IAP2_CTRL_ACK, 0, l->ack_num, 0,
                                  l->car_params, l->car_params_len, &len);
    if (pkt) {
        l->send_fn(l->ctx, pkt, len, "SYN+ACK (0xC0)");
        free(pkt);
    }
}

static void send_split_syn(iap2_link *l) {
    l->last_sent_seq = 0;
    size_t len = 0;
    uint8_t *p1 = build_link_pkt(IAP2_CTRL_SYN, 0, l->ack_num, 0,
                                 l->car_params, l->car_params_len, &len);
    if (p1) { l->send_fn(l->ctx, p1, len, "SYN (0x80)"); free(p1); }
    uint8_t *p2 = build_link_pkt(IAP2_CTRL_ACK, 0, l->ack_num, 0, NULL, 0, &len);
    if (p2) { l->send_fn(l->ctx, p2, len, "bare ACK"); free(p2); }
}

static void send_pure_ack(iap2_link *l) {
    size_t len = 0;
    uint8_t *pkt = build_link_pkt(IAP2_CTRL_ACK, l->last_sent_seq, l->ack_num, 0, NULL, 0, &len);
    if (pkt) {
        l->send_fn(l->ctx, pkt, len, "pure ACK");
        free(pkt);
    }
}

static void start_idps(iap2_link *l) {
    if (l->started_idps) return;
    l->started_idps = 1;
    ilog(l, "starting IDPS (0x1D00)");
    enqueue_ctrl(l, MSG_START_IDPS, NULL, 0, 0, "StartIDPS");
}

static void handle_ctrl_msg(iap2_link *l, const uint8_t *p, size_t plen) {
    if (plen < 6 || p[0] != 0x40 || p[1] != 0x40) return;
    uint16_t msg_id = (uint16_t)((p[4] << 8) | p[5]);
    ilog(l, "ctrl msg 0x%04x (%zu bytes)", msg_id, plen);

    switch (msg_id) {
        case MSG_ID_INFO:
            if (!l->accepted_id) {
                l->accepted_id = 1;
                ilog(l, "IdentificationInformation -> sending Accepted + RequestAuthCert");
                enqueue_ctrl(l, MSG_ID_ACCEPTED, NULL, 0, 0, "IdentificationAccepted");
                l->requested_cert = 1;
                enqueue_ctrl(l, MSG_REQ_AUTH_CERT, NULL, 0, 0, "RequestAuthCertificate");
            }
            break;
        case MSG_ID_REJECTED:
            ilog(l, "WARNING: car sent IdentificationRejected");
            break;
        case MSG_AUTH_CERT:
            if (!l->sent_challenge) {
                l->sent_challenge = 1;
                ilog(l, "AuthenticationCertificate -> sending 20-byte challenge");
                enqueue_ctrl(l, MSG_REQ_AUTH_CHALL, IAP2_CHALLENGE, sizeof IAP2_CHALLENGE,
                             0, "RequestAuthChallengeResponse");
            }
            break;
        case MSG_AUTH_CHALL_RESP:
            if (!l->auth_done) {
                l->auth_done = 1;
                ilog(l, "AuthenticationChallengeResponse -> sending AuthenticationSucceeded!");
                enqueue_ctrl(l, MSG_AUTH_SUCCEEDED, NULL, 0, 0, "AuthenticationSucceeded");
                if (l->ready_fn) l->ready_fn(l->ctx);
            }
            break;
        case MSG_AUTH_FAILED:
            ilog(l, "WARNING: car sent AuthenticationFailed");
            break;
        default:
            break;
    }
}

static void handle_packet(iap2_link *l, uint8_t ctrl, uint8_t seq, uint8_t ack,
                          uint8_t sess, const uint8_t *payload, size_t plen) {
    if (ctrl & IAP2_CTRL_RST) {
        ilog(l, "car sent RST");
        clear_outstanding(l);
        return;
    }
    if ((ctrl & IAP2_CTRL_ACK) && l->outstanding && ack == l->outstanding_seq) {
        ilog(l, "car ACKed seq=%u (%s)", ack, l->outstanding_label);
        clear_outstanding(l);
        pump_queue(l);
    }

    if (ctrl & IAP2_CTRL_SYN) {
        l->ack_num = seq;
        if (l->our_syn_sent) {
            l->re_syns++;
            if (l->re_syns % 2 == 0) {
                l->use_syn_ack = !l->use_syn_ack;
                clear_outstanding(l);
                clear_queue(l);
                l->started_idps = l->accepted_id = l->requested_cert = l->sent_challenge = l->auth_done = 0;
                if (l->use_syn_ack) send_syn_ack(l); else send_split_syn(l);
                l->established = 1;
                l->send_seq = 1;
                ilog(l, "re-SYN #%d -> switched to %s and restarting IDPS",
                     l->re_syns, l->use_syn_ack ? "0xC0 SYN+ACK" : "split SYN+ACK");
                start_idps(l);
            } else if (l->use_syn_ack) {
                uint8_t keep = l->last_sent_seq;
                send_syn_ack(l);
                l->last_sent_seq = keep;
            } else {
                send_pure_ack(l);
            }
            return;
        }
        size_t cplen = plen < sizeof l->car_params ? plen : sizeof l->car_params;
        memcpy(l->car_params, payload, cplen);
        l->car_params_len = cplen;
        if (l->use_syn_ack) send_syn_ack(l); else send_split_syn(l);
        l->our_syn_sent = 1;
        l->established = 1;
        l->send_seq = 1;
        ilog(l, "answered car SYN (seq=%u, %zu param bytes) -> established", seq, cplen);
        start_idps(l);
        return;
    }

    if (plen > 0) {
        l->ack_num = seq;
        send_pure_ack(l);
        if (sess == IAP2_SESSION_CTRL) {
            handle_ctrl_msg(l, payload, plen);
        }
    }
}

iap2_link *iap2_link_create(const char *tag, iap2_send_fn send_fn, iap2_ready_fn ready_fn,
                            iap2_log_fn log_fn, void *ctx) {
    iap2_link *l = (iap2_link *)calloc(1, sizeof *l);
    if (!l) return NULL;
    snprintf(l->tag, sizeof l->tag, "%s", tag ? tag : "iap2");
    l->send_fn = send_fn;
    l->ready_fn = ready_fn;
    l->log_fn = log_fn;
    l->ctx = ctx;
    l->use_syn_ack = 1;
    return l;
}

void iap2_link_destroy(iap2_link *l) {
    if (!l) return;
    clear_outstanding(l);
    clear_queue(l);
    free(l);
}

void iap2_link_feed(iap2_link *l, const uint8_t *data, size_t len) {
    if (!l || !data || len == 0) return;

    // Scan for 6-byte iAP2 detect sequence and echo it back immediately.
    for (size_t i = 0; i < len; i++) {
        if (data[i] == IAP2_DETECT[l->detect_state]) {
            l->detect_state++;
            if (l->detect_state == 6) {
                l->detect_state = 0;
                ilog(l, "received iAP2 detect -> echoing FF 55 02 00 EE 10");
                l->send_fn(l->ctx, IAP2_DETECT, 6, "detect echo");
            }
        } else {
            l->detect_state = (data[i] == IAP2_DETECT[0]) ? 1 : 0;
        }
    }

    if (l->rxlen + len > sizeof l->rxbuf) {
        l->rxlen = 0;
        if (len > sizeof l->rxbuf) return;
    }
    memcpy(l->rxbuf + l->rxlen, data, len);
    l->rxlen += len;

    size_t pos = 0;
    while (pos + 2 <= l->rxlen) {
        if (l->rxbuf[pos] != 0xFF || l->rxbuf[pos + 1] != 0x5A) {
            pos++;
            continue;
        }
        if (l->rxlen - pos < IAP2_LINK_HDR) break;
        size_t pkt_len = ((size_t)l->rxbuf[pos + 2] << 8) | l->rxbuf[pos + 3];
        uint32_t hsum = 0;
        for (int i = 0; i < IAP2_LINK_HDR; i++) hsum += l->rxbuf[pos + i];
        if ((hsum & 0xFF) != 0 || pkt_len < IAP2_LINK_HDR || pkt_len > sizeof l->rxbuf) {
            pos += 2;
            continue;
        }
        if (l->rxlen - pos < pkt_len) break;

        uint8_t ctrl = l->rxbuf[pos + 4];
        uint8_t seq  = l->rxbuf[pos + 5];
        uint8_t ack  = l->rxbuf[pos + 6];
        uint8_t sess = l->rxbuf[pos + 7];
        size_t plen  = (pkt_len > IAP2_LINK_HDR) ? (pkt_len - IAP2_LINK_HDR - 1) : 0;
        handle_packet(l, ctrl, seq, ack, sess, l->rxbuf + pos + IAP2_LINK_HDR, plen);
        pos += pkt_len;
    }

    if (pos > 0) {
        memmove(l->rxbuf, l->rxbuf + pos, l->rxlen - pos);
        l->rxlen -= pos;
    }
}

void iap2_link_tick(iap2_link *l) {
    if (!l || !l->outstanding) return;
    uint64_t now = now_ms();
    if (now - l->outstanding_sent_ms < 1000) return;
    if (l->retransmits >= 15) {
        ilog(l, "retransmit limit reached for %s", l->outstanding_label);
        clear_outstanding(l);
        pump_queue(l);
        return;
    }
    l->retransmits++;
    l->outstanding_sent_ms = now;
    l->send_fn(l->ctx, l->outstanding, l->outstanding_len, l->outstanding_label);
}

int iap2_link_is_ready(const iap2_link *l) {
    return l ? l->auth_done : 0;
}
