#include "bt_rfcomm.h"
#include "bt_hfp_dbus.h"
#include "aap_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define BT_MSG_WIFI_START_REQ    1
#define BT_MSG_WIFI_INFO_REQ     2
#define BT_MSG_WIFI_INFO_RESP    3
#define BT_MSG_WIFI_VER_REQ      4
#define BT_MSG_WIFI_VER_RESP     5
#define BT_MSG_WIFI_CONN_STATUS  6
#define BT_MSG_WIFI_START_RESP   7

struct bt_rfcomm {
    char ip[32];
    uint16_t port;
    char ssid[64];
    char psk[64];
    char bssid[32];
    const volatile int *aa_connected;
    bt_log_fn log_fn;
    void *ctx;
    volatile int stop;
    pthread_t th;
};

static void btlog(bt_rfcomm *bt, const char *fmt, ...) {
    if (!bt->log_fn) return;
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    bt->log_fn(bt->ctx, buf);
}

static int send_bt_msg(int fd, uint16_t type, const uint8_t *payload, size_t len) {
    uint8_t *pkt = (uint8_t *)malloc(4 + len);
    if (!pkt) return -1;
    pkt[0] = (uint8_t)(len >> 8);
    pkt[1] = (uint8_t)(len & 0xFF);
    pkt[2] = (uint8_t)(type >> 8);
    pkt[3] = (uint8_t)(type & 0xFF);
    if (len > 0) memcpy(pkt + 4, payload, len);
    size_t off = 0, total = 4 + len;
    while (off < total) {
        ssize_t w = write(fd, pkt + off, total - off);
        if (w <= 0) { free(pkt); return -1; }
        off += (size_t)w;
    }
    free(pkt);
    return 0;
}

static void send_wifi_start_req(bt_rfcomm *bt, int fd) {
    pb_buf b; pb_init(&b);
    pb_str(&b, 1, bt->ip);
    pb_int(&b, 2, bt->port);
    btlog(bt, "bt-aaw: -> WifiStartRequest (%s:%u)", bt->ip, bt->port);
    send_bt_msg(fd, BT_MSG_WIFI_START_REQ, b.buf, b.len);
    pb_free(&b);
}

static void send_wifi_info_resp(bt_rfcomm *bt, int fd) {
    pb_buf b; pb_init(&b);
    pb_str(&b, 1, bt->ssid);
    pb_str(&b, 2, bt->psk);
    pb_str(&b, 3, bt->bssid);
    pb_int(&b, 4, 8); // WPA2_PERSONAL
    pb_int(&b, 5, 0); // STATIC AP
    btlog(bt, "bt-aaw: -> WifiInfoResponse (ssid=%s bssid=%s)", bt->ssid, bt->bssid);
    send_bt_msg(fd, BT_MSG_WIFI_INFO_RESP, b.buf, b.len);
    pb_free(&b);
}

static void send_wifi_ver_resp(bt_rfcomm *bt, int fd) {
    pb_buf b; pb_init(&b);
    pb_int(&b, 1, 1); // major 1
    pb_int(&b, 2, 0); // minor 0
    pb_int(&b, 3, 0); // STATUS_SUCCESS
    btlog(bt, "bt-aaw: -> WifiVersionResponse (1.0 OK)");
    send_bt_msg(fd, BT_MSG_WIFI_VER_RESP, b.buf, b.len);
    pb_free(&b);
}

static void handle_rfcomm_session(bt_rfcomm *bt, int fd) {
    // Configure raw mode on /dev/rfcomm0 so no CR/LF or echo mangling occurs!
    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        tcsetattr(fd, TCSANOW, &tio);
    }

    btlog(bt, "bt-aaw: === /dev/rfcomm0 OPENED! Starting Wireless AA Wi-Fi handoff ===");
    send_wifi_start_req(bt, fd);

    uint8_t rx[2048];
    size_t rx_n = 0;

    while (!bt->stop) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr < 0) break;
        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;

        ssize_t r = read(fd, rx + rx_n, sizeof(rx) - rx_n);
        if (r <= 0) break;
        rx_n += (size_t)r;

        while (rx_n >= 4) {
            uint16_t plen = (uint16_t)((rx[0] << 8) | rx[1]);
            uint16_t type = (uint16_t)((rx[2] << 8) | rx[3]);
            if (plen > 1024) { rx_n = 0; break; }
            if (rx_n < (size_t)(4 + plen)) break;

            btlog(bt, "bt-aaw: <- msg type=%u len=%u", type, plen);
            if (type == BT_MSG_WIFI_INFO_REQ) {
                send_wifi_info_resp(bt, fd);
            } else if (type == BT_MSG_WIFI_VER_REQ) {
                send_wifi_ver_resp(bt, fd);
                send_wifi_start_req(bt, fd);
            } else if (type == BT_MSG_WIFI_START_RESP) {
                btlog(bt, "bt-aaw: === Phone accepted WifiStartRequest! Waiting for TCP :%u ===", bt->port);
            } else if (type == BT_MSG_WIFI_CONN_STATUS) {
                uint64_t st = 0;
                pb_get_varint(rx + 4, plen, 1, &st);
                btlog(bt, "bt-aaw: phone WifiConnectStatus=%llu", (unsigned long long)st);
            }

            size_t consumed = 4 + plen;
            memmove(rx, rx + consumed, rx_n - consumed);
            rx_n -= consumed;
        }
    }
    btlog(bt, "bt-aaw: /dev/rfcomm0 closed");
}

static uint64_t bt_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void *bt_thread(void *arg) {
    bt_rfcomm *bt = (bt_rfcomm *)arg;
    btlog(bt, "bt-aaw: watching /dev/rfcomm0 + universal HFP auto-connect via hfpd D-Bus");
    uint64_t last_hfp_ms = 0;
    int mac_idx = 0;
    while (!bt->stop) {
        if (access("/dev/rfcomm0", R_OK | W_OK) != 0) {
            int connected = (bt->aa_connected && *bt->aa_connected);
            uint64_t now = bt_mono_ms();
            if (!connected && (last_hfp_ms == 0 || now - last_hfp_ms >= 7000ULL)) {
                last_hfp_ms = now;
                char macs[8][18];
                int n = bt_hfp_load_paired_macs(macs, 8);
                if (n > 0) {
                    const char *target = macs[mac_idx % n];
                    mac_idx++;
                    bt_hfp_connect_mac(target, bt->log_fn, bt->ctx);
                }
            }
            usleep(300000);
            continue;
        }
        int fd = open("/dev/rfcomm0", O_RDWR | O_NOCTTY);
        if (fd < 0) {
            usleep(300000);
            continue;
        }
        handle_rfcomm_session(bt, fd);
        close(fd);
        last_hfp_ms = bt_mono_ms();
        sleep(2);
    }
    return NULL;
}

bt_rfcomm *bt_rfcomm_start(const char *ip, uint16_t port,
                           const char *ssid, const char *psk, const char *bssid,
                           const volatile int *aa_connected,
                           bt_log_fn log_fn, void *ctx) {
    bt_rfcomm *bt = (bt_rfcomm *)calloc(1, sizeof *bt);
    if (!bt) return NULL;
    snprintf(bt->ip, sizeof bt->ip, "%s", ip ? ip : "192.168.50.2");
    bt->port = port ? port : 5277;
    snprintf(bt->ssid, sizeof bt->ssid, "%s", ssid ? ssid : "");
    snprintf(bt->psk, sizeof bt->psk, "%s", psk ? psk : "");
    snprintf(bt->bssid, sizeof bt->bssid, "%s", bssid ? bssid : "");
    bt->aa_connected = aa_connected;
    bt->log_fn = log_fn;
    bt->ctx = ctx;
    pthread_create(&bt->th, NULL, bt_thread, bt);
    return bt;
}

void bt_rfcomm_stop(bt_rfcomm *bt) {
    if (!bt) return;
    bt->stop = 1;
    pthread_join(bt->th, NULL);
    free(bt);
}
