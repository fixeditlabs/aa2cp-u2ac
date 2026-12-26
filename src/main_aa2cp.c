// main_aa2cp.c — Wireless Android Auto -> Wired Apple CarPlay bridge for CarlinKit 5.0 (U2AC).
// Copyright (C) 2026 FixedItLabs. Licensed under the GNU GPL v3.0 (see LICENSE).
// CarPlay protocol core in ../carplay/ is forked from hatak30/cp-bridge (oss32/carplay, GPL-3.0).
#include "../carplay/carplay_engine.h"
#include "../carplay/cp_aac.h"
int cp_aac_dec_config(cp_aac_dec *d, const uint8_t *asc, size_t n);
#include "aap_hu.h"
#include "aap_tls.h"
#include "bt_hfp_dbus.h"
#include "bt_rfcomm.h"
#include "hid_touch.h"
#include "iap2_link.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile int g_stop = 0;
static FILE *g_logf = NULL;

static void on_sig(int s) { (void)s; g_stop = 1; }

static void app_log(const char *fmt, ...) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    char line[512];
    int p = snprintf(line, sizeof line, "[%4ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000L);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + p, sizeof line - (size_t)p, fmt, ap);
    va_end(ap);
    printf("%s\n", line);
    fflush(stdout);
    if (g_logf) {
        fprintf(g_logf, "%s\n", line);
        fflush(g_logf);
    }
}

// ---- Simple stereo PCM ring buffer (44.1 kHz s16le stereo, capacity in stereo frames) ------------
#define RING_FRAMES 65536

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

typedef struct {
    int16_t data[RING_FRAMES * 2];
    size_t rd, wr, count;
    pthread_mutex_t mx;
} pcm_ring;

static void ring_init(pcm_ring *r) {
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->mx, NULL);
}

static void ring_push(pcm_ring *r, const int16_t *frames, size_t nframes) {
    pthread_mutex_lock(&r->mx);
    for (size_t i = 0; i < nframes; i++) {
        if (r->count == RING_FRAMES) {
            r->rd = (r->rd + 1) % RING_FRAMES;
            r->count--;
        }
        r->data[r->wr * 2]     = frames[i * 2];
        r->data[r->wr * 2 + 1] = frames[i * 2 + 1];
        r->wr = (r->wr + 1) % RING_FRAMES;
        r->count++;
    }
    pthread_mutex_unlock(&r->mx);
}

static size_t ring_pop(pcm_ring *r, int16_t *dst, size_t max_frames) {
    pthread_mutex_lock(&r->mx);
    size_t n = r->count < max_frames ? r->count : max_frames;
    for (size_t i = 0; i < n; i++) {
        dst[i * 2]     = r->data[r->rd * 2];
        dst[i * 2 + 1] = r->data[r->rd * 2 + 1];
        r->rd = (r->rd + 1) % RING_FRAMES;
    }
    r->count -= n;
    pthread_mutex_unlock(&r->mx);
    return n;
}

static size_t ring_avail(pcm_ring *r) {
    pthread_mutex_lock(&r->mx);
    size_t c = r->count;
    pthread_mutex_unlock(&r->mx);
    return c;
}

static void ring_clear(pcm_ring *r) {
    pthread_mutex_lock(&r->mx);
    r->rd = r->wr = r->count = 0;
    pthread_mutex_unlock(&r->mx);
}

static inline int16_t clamp_s16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

typedef struct {
    // CarPlay side
    pthread_mutex_t cp_mx;
    cp_engine *cp;
    iap2_link *sess_iap;
    volatile int cp_ready;
    volatile int cp_ended;
    volatile int waiting_idr;
    int disp_w, disp_h;
    int aa_w, aa_h;

    uint8_t sps_pps[512];
    size_t  sps_pps_len;

    // HID touchscreen + steering-wheel buttons
    hid_touch touch;

    // Android Auto side
    aap_hu *aa;
    volatile int aa_connected;

    // 2-channel 44.1 kHz stereo audio mixer (media + speech/system)
    pcm_ring media_ring;
    pcm_ring speech_ring;
    double resamp_pos_media;
    double resamp_pos_speech;
    volatile uint64_t last_media_us;
    volatile uint64_t last_speech_us;
    volatile int audio_reclaim_needed;
    pthread_t th_mixer;
    volatile int mixer_run;
    uint64_t audio_pkts;

    // Car Microphone thread (CarPlay AAC-ELD 24kHz mono -> 16kHz mono PCM -> AA CH_MIC)
    volatile int mic_active;
    pthread_t th_mic;
    int mic_thread_up;
    pthread_mutex_t mic_mx;
} bridge_ctx;

// ---- Audio mixer thread (exact 23.22 ms monotonic pacing, smooth Maps voice ducking) -------------

static void *audio_mixer_thread(void *arg) {
    bridge_ctx *b = (bridge_ctx *)arg;
    int16_t mbuf[1024 * 2], sbuf[1024 * 2], mix[1024 * 2];
    uint64_t next_us = 0;
    uint64_t duck_until_us = 0;

    while (!g_stop && b->mixer_run) {
        if (b->mic_active) {
            next_us = 0;
            usleep(10000);
            continue;
        }
        uint64_t now = mono_us();
        size_t ma = ring_avail(&b->media_ring);
        size_t sa = ring_avail(&b->speech_ring);
        int media_ready  = (ma >= 1024) || (ma > 0 && now > b->last_media_us + 60000ULL);
        int speech_ready = (sa >= 1024) || (sa > 0 && now > b->last_speech_us + 60000ULL);

        if (!media_ready && !speech_ready) {
            next_us = 0;
            usleep(5000);
            continue;
        }

        pthread_mutex_lock(&b->cp_mx);
        cp_engine *eng = (b->cp && b->cp_ready && !b->cp_ended) ? b->cp : NULL;
        pthread_mutex_unlock(&b->cp_mx);
        if (!eng) {
            next_us = 0;
            usleep(20000);
            continue;
        }

        if (b->audio_reclaim_needed) {
            b->audio_reclaim_needed = 0;
            cp_engine_take_audio(eng);
        }

        if (next_us == 0 || now > next_us + 150000ULL) {
            next_us = now;
        } else if (now < next_us) {
            uint64_t wait_us = next_us - now;
            if (wait_us > 50000ULL) wait_us = 50000ULL;
            usleep((useconds_t)wait_us);
            now = mono_us();
        }

        size_t mn = media_ready  ? ring_pop(&b->media_ring, mbuf, 1024) : 0;
        size_t sn = speech_ready ? ring_pop(&b->speech_ring, sbuf, 1024) : 0;
        if (mn == 0 && sn == 0) continue;

        if (sn > 0) duck_until_us = now + 150000ULL;
        int duck = (sn > 0 || now < duck_until_us);

        for (size_t i = 0; i < 1024; i++) {
            int32_t ml = (i < mn) ? mbuf[i * 2] : 0;
            int32_t mr = (i < mn) ? mbuf[i * 2 + 1] : 0;
            int32_t sl = (i < sn) ? sbuf[i * 2] : 0;
            int32_t sr = (i < sn) ? sbuf[i * 2 + 1] : 0;
            if (duck && mn > 0) {
                ml = (ml * 30) / 100;
                mr = (mr * 30) / 100;
            }
            mix[i * 2]     = clamp_s16(ml + sl);
            mix[i * 2 + 1] = clamp_s16(mr + sr);
        }

        cp_engine_send_audio(eng, mix, 1024);
        b->audio_pkts++;
        if (b->audio_pkts == 1 || b->audio_pkts % 250 == 0) {
            app_log("[audio] mixer block #%llu (m=%zu/%zu s=%zu/%zu)",
                    (unsigned long long)b->audio_pkts, mn, ma, sn, sa);
        }
        // Nominal 1024/44100 = 23220 us; catch up slightly if ring backlog > ~270 ms
        next_us += (ma > 12000 || sa > 12000) ? 22600ULL : 23220ULL;
    }
    return NULL;
}

// ---- Car Microphone reader thread (24kHz AAC-ELD -> 16kHz mono PCM -> AA CH_MIC) -----------------

static void *car_mic_thread(void *arg) {
    bridge_ctx *b = (bridge_ctx *)arg;
    // Exact ISO/IEC 14496-3 AudioSpecificConfig for AOT_ER_AAC_ELD (39), 24 kHz (idx=6), mono (ch=1):
    //   480 samples/frame (frameLengthFlag=1): F8 EC 30 00
    //   512 samples/frame (frameLengthFlag=0): F8 EC 20 00
    static const uint8_t ELD_24K_480_ASC[4] = { 0xF8, 0xEC, 0x30, 0x00 };
    static const uint8_t ELD_24K_512_ASC[4] = { 0xF8, 0xEC, 0x20, 0x00 };
    cp_aac_dec *dec = cp_aac_dec_open(39 /* AOT_ER_AAC_ELD */, 24000, 1);
    int asc_cfg_rc = dec ? cp_aac_dec_config(dec, ELD_24K_480_ASC, sizeof ELD_24K_480_ASC) : -1;
    int using_512 = 0;

    uint8_t raw[2048];
    int16_t pcm24[1024];
    int16_t pcm16[1024];
    double pos = 0.0;
    uint64_t mic_frames = 0;
    int raw_pkts = 0, consec_fail = 0;

    app_log("[mic] car mic reader started (dec=%s asc480_rc=%d)", dec ? "fdk-aac" : "none", asc_cfg_rc);
    while (!g_stop && b->mic_active) {
        pthread_mutex_lock(&b->cp_mx);
        cp_engine *eng = (b->cp && b->cp_ready && !b->cp_ended) ? b->cp : NULL;
        pthread_mutex_unlock(&b->cp_mx);
        if (!eng) { usleep(20000); continue; }

        int nbytes = cp_engine_read_car_mic(eng, (int16_t *)raw, (int)(sizeof(raw) / 2));
        if (nbytes <= 0) {
            usleep(10000);
            continue;
        }
        raw_pkts++;
        if (raw_pkts == 1) {
            app_log("[mic] pkt #1 (%d B): %02x %02x %02x %02x %02x %02x %02x %02x",
                    nbytes,
                    nbytes > 0 ? raw[0] : 0, nbytes > 1 ? raw[1] : 0,
                    nbytes > 2 ? raw[2] : 0, nbytes > 3 ? raw[3] : 0,
                    nbytes > 4 ? raw[4] : 0, nbytes > 5 ? raw[5] : 0,
                    nbytes > 6 ? raw[6] : 0, nbytes > 7 ? raw[7] : 0);
        }
        if (dec) {
            int n24 = cp_aac_dec_frame(dec, raw, (size_t)nbytes, pcm24, 1024);
            if (n24 <= 0) {
                consec_fail++;
                if (consec_fail <= 3) {
                    app_log("[mic] fdk-aac dec err=%d (0x%x) on pkt #%d (%d B, mode=%d)",
                            n24, (unsigned)(-n24), raw_pkts, nbytes, using_512 ? 512 : 480);
                }
                if (!using_512 && consec_fail == 3) {
                    app_log("[mic] switching AAC-ELD decoder ASC to 512-sample (F8 EC 20 00)");
                    cp_aac_dec_close(dec);
                    dec = cp_aac_dec_open(39, 24000, 1);
                    if (dec) cp_aac_dec_config(dec, ELD_24K_512_ASC, sizeof ELD_24K_512_ASC);
                    using_512 = 1;
                    consec_fail = 0;
                    n24 = dec ? cp_aac_dec_frame(dec, raw, (size_t)nbytes, pcm24, 1024) : -1;
                }
            }
            if (n24 > 1) {
                consec_fail = 0;
                // Downsample 24000 Hz mono -> 16000 Hz mono (step = 1.5)
                int out_n = 0;
                while ((int)pos + 1 < n24 && out_n < 1024) {
                    int i0 = (int)pos;
                    double frac = pos - (double)i0;
                    pcm16[out_n++] = (int16_t)(pcm24[i0] + (pcm24[i0 + 1] - pcm24[i0]) * frac);
                    pos += 1.5;
                }
                pos -= (double)n24;
                if (pos < 0.0) pos = 0.0;
                if (out_n > 0) {
                    aap_hu_mic_push(b->aa, (const uint8_t *)pcm16, (size_t)out_n * 2);
                    mic_frames++;
                    if (mic_frames == 1 || mic_frames % 50 == 0) {
                        app_log("[mic] pushed frame #%llu (%d samples @16kHz from %d @24kHz)",
                                (unsigned long long)mic_frames, out_n, n24);
                    }
                }
            }
        }
    }

    if (dec) cp_aac_dec_close(dec);
    app_log("[mic] car mic reader stopped (%llu frames from %d raw pkts)", (unsigned long long)mic_frames, raw_pkts);
    return NULL;
}

static void set_car_mic(bridge_ctx *b, int open) {
    pthread_mutex_lock(&b->mic_mx);
    if (open && !b->mic_active) {
        pthread_mutex_lock(&b->cp_mx);
        cp_engine *eng = (b->cp && b->cp_ready && !b->cp_ended) ? b->cp : NULL;
        pthread_mutex_unlock(&b->cp_mx);
        if (eng && cp_engine_start_mic(eng) == 0) {
            b->mic_active = 1;
            pthread_create(&b->th_mic, NULL, car_mic_thread, b);
            b->mic_thread_up = 1;
        }
    } else if (!open && b->mic_active) {
        b->mic_active = 0;
        if (b->mic_thread_up) {
            pthread_join(b->th_mic, NULL);
            b->mic_thread_up = 0;
        }
        pthread_mutex_lock(&b->cp_mx);
        cp_engine *eng = (b->cp && b->cp_ready && !b->cp_ended) ? b->cp : NULL;
        pthread_mutex_unlock(&b->cp_mx);
        if (eng) cp_engine_stop_mic(eng);
    }
    pthread_mutex_unlock(&b->mic_mx);
}

// ---- Android Auto callbacks ----------------------------------------------------------------------

static void on_aa_log(void *ctx, const char *line) {
    (void)ctx;
    app_log("[aa] %s", line);
}

static void on_aa_connected(void *ctx, int connected) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    b->aa_connected = connected;
    if (!connected) {
        set_car_mic(b, 0);
        ring_clear(&b->media_ring);
        ring_clear(&b->speech_ring);
    }
    app_log("[bridge] === Android Auto %s ===", connected ? "CONNECTED" : "DISCONNECTED");
}

static int is_h264_idr(const uint8_t *p, size_t n) {
    for (size_t i = 0; i + 4 < n; i++) {
        if (p[i] == 0 && p[i + 1] == 0) {
            if (p[i + 2] == 1 && (p[i + 3] & 0x1F) == 5) return 1;
            if (p[i + 2] == 0 && p[i + 3] == 1 && i + 4 < n && (p[i + 4] & 0x1F) == 5) return 1;
        }
    }
    return 0;
}

static void on_aa_video(void *ctx, const uint8_t *annex_b, size_t len, int is_config) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    pthread_mutex_lock(&b->cp_mx);
    if (is_config && len <= sizeof b->sps_pps) {
        memcpy(b->sps_pps, annex_b, len);
        b->sps_pps_len = len;
    }
    if (b->cp && b->cp_ready && !b->cp_ended) {
        if (!is_config && b->waiting_idr) {
            if (is_h264_idr(annex_b, len)) {
                b->waiting_idr = 0;
                app_log("[bridge] === FRESH IDR KEYFRAME (%zu bytes) -> clean CarPlay frame #1! ===", len);
                cp_engine_send_video(b->cp, annex_b, len, 0);
            }
            // Drop stale P-frames until fresh IDR arrives!
        } else {
            cp_engine_send_video(b->cp, annex_b, len, is_config);
        }
    }
    pthread_mutex_unlock(&b->cp_mx);
}

static void on_aa_audio(void *ctx, int type, const uint8_t *pcm, size_t len) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    if (!pcm || len < 4) return;

    const int16_t *in = (const int16_t *)pcm;
    int16_t out[2048 * 2];

    if (type == 0) {
        // CH_MEDIA: 48000 Hz stereo -> 44100 Hz stereo (chunked loop so no burst is ever truncated)
        int in_frames = (int)(len / 4);
        if (in_frames < 2) return;
        const double step = 48000.0 / 44100.0;
        double pos = b->resamp_pos_media;
        while ((int)pos + 1 < in_frames) {
            int out_frames = 0;
            while ((int)pos + 1 < in_frames && out_frames < 2048) {
                int i0 = (int)pos;
                double frac = pos - (double)i0;
                int16_t l0 = in[i0 * 2],       r0 = in[i0 * 2 + 1];
                int16_t l1 = in[(i0 + 1) * 2], r1 = in[(i0 + 1) * 2 + 1];
                out[out_frames * 2]     = (int16_t)(l0 + (l1 - l0) * frac);
                out[out_frames * 2 + 1] = (int16_t)(r0 + (r1 - r0) * frac);
                out_frames++;
                pos += step;
            }
            if (out_frames > 0) ring_push(&b->media_ring, out, (size_t)out_frames);
        }
        b->resamp_pos_media = pos - (double)in_frames;
        if (b->resamp_pos_media < 0.0) b->resamp_pos_media = 0.0;
        b->last_media_us = mono_us();
    } else {
        // CH_SPEECH (1) / CH_SYSTEM (2): 16000 Hz mono -> 44100 Hz stereo (chunked loop!)
        int in_frames = (int)(len / 2);
        if (in_frames < 2) return;
        const double step = 16000.0 / 44100.0;
        double pos = b->resamp_pos_speech;
        while ((int)pos + 1 < in_frames) {
            int out_frames = 0;
            while ((int)pos + 1 < in_frames && out_frames < 2048) {
                int i0 = (int)pos;
                double frac = pos - (double)i0;
                int16_t s = (int16_t)(in[i0] + (in[i0 + 1] - in[i0]) * frac);
                out[out_frames * 2]     = s;
                out[out_frames * 2 + 1] = s;
                out_frames++;
                pos += step;
            }
            if (out_frames > 0) ring_push(&b->speech_ring, out, (size_t)out_frames);
        }
        b->resamp_pos_speech = pos - (double)in_frames;
        if (b->resamp_pos_speech < 0.0) b->resamp_pos_speech = 0.0;
        b->last_speech_us = mono_us();
    }
}

static void on_aa_mic(void *ctx, int open) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    set_car_mic(b, open);
}

// ---- CarPlay callbacks ---------------------------------------------------------------------------

static void sess_iap_send(void *ctx, const uint8_t *data, size_t len, const char *label) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    if (b->cp) {
        cp_engine_send_iap(b->cp, data, len);
        app_log("[sess-iap2] TX %zu B (%s)", len, label ? label : "");
    }
}

static void sess_iap_ready(void *ctx) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    app_log("[sess-iap2] === IN-SESSION iAP2 READY ===");
    if (b->cp) cp_engine_notify_iap_ready(b->cp);
}

static void sess_iap_log(void *ctx, const char *line) { (void)ctx; app_log("%s", line); }
static void on_cp_log(void *ctx, const char *line)    { (void)ctx; app_log("[cp] %s", line); }

static void on_cp_display(void *ctx, int w, int h, const char *uuid) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    b->disp_w = w > 0 ? w : 1280;
    b->disp_h = h > 0 ? h : 720;
    app_log("[cp] === BYD DISPLAY: %dx%d uuid=%s ===", w, h, uuid ? uuid : "");
}

static void on_cp_started(void *ctx) {
    (void)ctx;
    app_log("[cp] === CARPLAY SESSION STARTED ===");
}

static void on_cp_ended(void *ctx) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    b->cp_ended = 1;
    b->cp_ready = 0;
    app_log("[cp] === CARPLAY SESSION ENDED ===");
}

static void on_cp_command(void *ctx, cp_command cmd, long arg0, const char *str,
                          const uint8_t *data, size_t n) {
    bridge_ctx *b = (bridge_ctx *)ctx;
    if (cmd == CP_CMD_IAP_MESSAGE) {
        if (b->sess_iap) iap2_link_feed(b->sess_iap, data, n);
    } else if (cmd == CP_CMD_HID_DEVICE) {
        int kind = hid_touch_parse_desc(&b->touch, str, data, n);
        if (kind == 1) {
            app_log("[hid] registered BYD touchscreen (uuid=%s) x=%lld..%lld y=%lld..%lld repId=%d",
                    b->touch.touch_uuid, (long long)b->touch.x_min, (long long)b->touch.x_max,
                    (long long)b->touch.y_min, (long long)b->touch.y_max,
                    b->touch.uses_report_id ? b->touch.report_id : -1);
        } else if (kind == 2) {
            app_log("[hid] registered BYD steering-wheel buttons (uuid=%s) total_btns=%d",
                    b->touch.btn_uuid, b->touch.n_btns);
        }
    } else if (cmd == CP_CMD_HID_REPORT) {
        int kc = hid_touch_decode_button(&b->touch, str, data, n);
        if (kc > 0) {
            app_log("[hid] button press (uuid=%s) -> Android keycode %d", str ? str : "", kc);
            aap_hu_key(b->aa, kc, 1);
            aap_hu_key(b->aa, kc, 0);
            return;
        }
        float nx = 0, ny = 0;
        int action = 0;
        if (hid_touch_decode(&b->touch, str, data, n, &nx, &ny, &action)) {
            int tx = (int)(nx * (float)b->aa_w);
            int ty = (int)(ny * (float)b->aa_h);
            aap_hu_touch(b->aa, tx, ty, action);
        }
    } else if (cmd == CP_CMD_REQUEST_SIRI) {
        app_log("[hid] car voice button (siriAction=%ld) -> triggering AA Voice Assist", arg0);
        if (arg0 == 1 || arg0 == 2) {
            aap_hu_key(b->aa, 231 /* KEYCODE_VOICE_ASSIST */, 1);
            aap_hu_key(b->aa, 231, 0);
        }
    } else if (cmd == CP_CMD_SET_NIGHT_MODE) {
        aap_hu_set_night(b->aa, arg0 != 0);
    } else if (cmd == CP_CMD_REQUEST_UI) {
        if (b->cp) cp_engine_take_screen(b->cp);
    } else if (cmd == CP_CMD_CHANGE_MODES) {
        app_log("[cp] CHANGE_MODES (%s -> owner=%ld)", str ? str : "", arg0);
        if (arg0 == 2 && !b->mic_active) {
            b->audio_reclaim_needed = 1;
        }
    }
}

// ---- Pure-C runtime helpers (zero shell invocations, auto-reads dongle config) ------------------

static void pause_process_by_name(const char *target_comm) {
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char path[64], comm[64];
        snprintf(path, sizeof path, "/proc/%s/comm", de->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(comm, sizeof comm, f)) {
            comm[strcspn(comm, "\r\n")] = '\0';
            if (strcmp(comm, target_comm) == 0) {
                pid_t pid = (pid_t)atoi(de->d_name);
                if (pid > 1) kill(pid, SIGSTOP);
            }
        }
        fclose(f);
    }
    closedir(d);
}

static void load_hostapd_wifi(char *ssid, size_t ssid_cap,
                              char *psk, size_t psk_cap,
                              char *bssid, size_t bssid_cap) {
    FILE *f = fopen("/etc/hostapd.conf", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = '\0';
            if (strncmp(line, "ssid=", 5) == 0 && !ssid[0]) {
                snprintf(ssid, ssid_cap, "%s", line + 5);
            } else if (strncmp(line, "wpa_passphrase=", 15) == 0 && !psk[0]) {
                snprintf(psk, psk_cap, "%s", line + 15);
            }
        }
        fclose(f);
    }
    if (!bssid[0]) {
        FILE *mf = fopen("/sys/class/net/wlan0/address", "r");
        if (mf) {
            char mac[32];
            if (fgets(mac, sizeof mac, mf)) {
                mac[strcspn(mac, "\r\n")] = '\0';
                for (size_t i = 0; mac[i]; i++) mac[i] = (char)toupper((unsigned char)mac[i]);
                snprintf(bssid, bssid_cap, "%s", mac);
            }
            fclose(mf);
        }
    }
}

static int load_riddle_rhd(void) {
    FILE *f = fopen("/etc/riddle.conf", "r");
    if (!f) return 0;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    const char *p = strstr(buf, "\"CarDrivePosition\"");
    if (p) {
        p = strchr(p, ':');
        if (p) return atoi(p + 1) == 1 ? 1 : 0;
    }
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    const char *car_host = "fe80::ff:fe00:1%usb0";
    uint16_t car_port = 7000;
    const char *pem_path = "/root/aa_hu.pem";
    const char *aa_connect = NULL;
    uint16_t aa_port = 5277;
    int width = 1280, height = 720, fps = 30, dpi = 160;
    int no_car = 0;
    int rhd = -1; // -1 = auto-detect from /etc/riddle.conf
    char wifi_ssid[64] = {0}, wifi_psk[64] = {0}, wifi_bssid[32] = {0};

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--car-host") == 0 && i + 1 < argc) car_host = argv[++i];
        else if (strcmp(argv[i], "--car-port") == 0 && i + 1 < argc) car_port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--pem") == 0 && i + 1 < argc) pem_path = argv[++i];
        else if (strcmp(argv[i], "--aa-connect") == 0 && i + 1 < argc) aa_connect = argv[++i];
        else if (strcmp(argv[i], "--aa-port") == 0 && i + 1 < argc) aa_port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) width = atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) height = atoi(argv[++i]);
        else if (strcmp(argv[i], "--ssid") == 0 && i + 1 < argc) snprintf(wifi_ssid, sizeof wifi_ssid, "%s", argv[++i]);
        else if (strcmp(argv[i], "--psk") == 0 && i + 1 < argc) snprintf(wifi_psk, sizeof wifi_psk, "%s", argv[++i]);
        else if (strcmp(argv[i], "--bssid") == 0 && i + 1 < argc) snprintf(wifi_bssid, sizeof wifi_bssid, "%s", argv[++i]);
        else if (strcmp(argv[i], "--rhd") == 0) rhd = 1;
        else if (strcmp(argv[i], "--lhd") == 0) rhd = 0;
        else if (strcmp(argv[i], "--no-car") == 0) no_car = 1;
        else if (strcmp(argv[i], "--test-tls") == 0) {
            aap_tls *t = aap_tls_create(pem_path);
            if (!t) { printf("TLS self-test FAILED for %s\n", pem_path); return 1; }
            uint8_t out[4096]; size_t olen = 0;
            int rc = aap_tls_handshake_step(t, NULL, 0, out, sizeof out, &olen);
            printf("TLS self-test OK! ClientHello=%zu bytes (rc=%d)\n", olen, rc);
            aap_tls_destroy(t);
            return 0;
        }
        else if (strcmp(argv[i], "--hfp-connect") == 0 && i + 1 < argc) {
            const char *mac = argv[++i];
            int rc = bt_hfp_connect_mac(mac, on_aa_log, NULL);
            printf("HFP connect %s -> rc=%d\n", mac, rc);
            return rc == 0 ? 0 : 1;
        }
        else if (strcmp(argv[i], "--version") == 0) {
            printf("aa2cp-u2ac 0.7.0 (FixedItLabs — Universal HFP auto-connect + monotonic audio + 24kHz ELD mic)\n");
            return 0;
        }
    }

    load_hostapd_wifi(wifi_ssid, sizeof wifi_ssid, wifi_psk, sizeof wifi_psk, wifi_bssid, sizeof wifi_bssid);
    if (rhd < 0) rhd = load_riddle_rhd();

    g_logf = fopen("/tmp/aa2cp.log", "w");
    app_log("=== aa2cp-u2ac 0.7.0 starting (car=%s:%u, aa_port=%u, %dx%d@%d %s, wifi=%s/%s) ===",
            no_car ? "(disabled)" : car_host, car_port, aa_port, width, height, fps,
            rhd ? "RHD" : "LHD", wifi_ssid[0] ? wifi_ssid : "(unset)",
            wifi_bssid[0] ? wifi_bssid : "(unset)");

    bridge_ctx b;
    memset(&b, 0, sizeof b);
    pthread_mutex_init(&b.cp_mx, NULL);
    pthread_mutex_init(&b.mic_mx, NULL);
    ring_init(&b.media_ring);
    ring_init(&b.speech_ring);
    hid_touch_init(&b.touch);
    b.disp_w = width;
    b.disp_h = height;
    b.aa_w = width;
    b.aa_h = height;

    b.mixer_run = 1;
    pthread_create(&b.th_mixer, NULL, audio_mixer_thread, &b);

    aap_hu_config acfg;
    memset(&acfg, 0, sizeof acfg);
    acfg.pem_path = pem_path;
    acfg.connect_host = aa_connect;
    acfg.port = aa_port;
    acfg.width = width;
    acfg.height = height;
    acfg.fps = fps;
    acfg.dpi = dpi;
    acfg.rhd = rhd;

    aap_hu_callbacks acb;
    memset(&acb, 0, sizeof acb);
    acb.ctx = &b;
    acb.on_video = on_aa_video;
    acb.on_audio = on_aa_audio;
    acb.on_mic = on_aa_mic;
    acb.on_connected = on_aa_connected;
    acb.on_log = on_aa_log;

    b.aa = aap_hu_start(&acfg, &acb);
    if (!b.aa) {
        app_log("[bridge] FATAL: failed to start aap_hu");
        return 1;
    }

    // Start Wireless AA Bluetooth /dev/rfcomm0 bootstrapper + universal HFP auto-connect
    bt_rfcomm *bt = NULL;
    if (!aa_connect) {
        bt = bt_rfcomm_start("192.168.50.2", aa_port, wifi_ssid, wifi_psk, wifi_bssid,
                             &b.aa_connected, on_aa_log, &b);
    }

    if (no_car) {
        app_log("[bridge] --no-car mode: waiting for Android Auto phone on :%u...", aa_port);
        while (!g_stop) sleep(1);
    } else {
        while (!g_stop) {
            if (!b.aa_connected) {
                usleep(250000);
                continue;
            }

            app_log("[bridge] AA phone connected! Pausing fakeiOSDevice & connecting Wired CarPlay to %s:%u...", car_host, car_port);
            pause_process_by_name("fakeiOSDevice");
            b.cp_ended = 0;
            b.cp_ready = 0;
            b.sess_iap = iap2_link_create("sess-iap2", sess_iap_send, sess_iap_ready, sess_iap_log, &b);

            cp_config ccfg;
            memset(&ccfg, 0, sizeof ccfg);
            ccfg.device_id = "02:00:00:00:00:02";
            ccfg.name = "AutoKit";
            ccfg.model = "iPhone14,2";
            ccfg.os_build = "21E236";
            ccfg.source_version = "620.8.2";
            ccfg.listen_port = 49431;
            ccfg.media_latency_ms = 350;

            cp_callbacks ccb;
            memset(&ccb, 0, sizeof ccb);
            ccb.ctx = &b;
            ccb.on_log = on_cp_log;
            ccb.on_display = on_cp_display;
            ccb.on_session_started = on_cp_started;
            ccb.on_session_ended = on_cp_ended;
            ccb.on_command = on_cp_command;

            cp_engine *eng = cp_engine_create(&ccfg, &ccb);
            pthread_mutex_lock(&b.cp_mx);
            b.cp = eng;
            pthread_mutex_unlock(&b.cp_mx);

            cp_peer peer = { .host = car_host, .port = car_port, .txt_device_id = NULL };
            if (cp_engine_connect(eng, &peer) == 0) {
                for (int i = 0; i < 15 && !g_stop && !b.cp_ended && !iap2_link_is_ready(b.sess_iap); i++) {
                    usleep(200000);
                    iap2_link_tick(b.sess_iap);
                }
                if (!iap2_link_is_ready(b.sess_iap)) {
                    cp_engine_notify_iap_ready(eng);
                }
                cp_engine_take_screen(eng);

                pthread_mutex_lock(&b.cp_mx);
                b.waiting_idr = 1;
                b.cp_ready = 1;
                if (b.sps_pps_len > 0) {
                    app_log("[bridge] pushing cached AA SPS/PPS (%zu bytes) & requesting fresh IDR", b.sps_pps_len);
                    cp_engine_send_video(eng, b.sps_pps, b.sps_pps_len, 1);
                }
                pthread_mutex_unlock(&b.cp_mx);
                aap_hu_request_keyframe(b.aa);

                while (!g_stop && !b.cp_ended && b.aa_connected) {
                    usleep(200000);
                    iap2_link_tick(b.sess_iap);
                }
            } else {
                app_log("[bridge] CarPlay connect to %s:%u failed, retrying in 2s", car_host, car_port);
            }

            set_car_mic(&b, 0);
            pthread_mutex_lock(&b.cp_mx);
            b.cp_ready = 0;
            b.cp = NULL;
            pthread_mutex_unlock(&b.cp_mx);

            cp_engine_shutdown(eng);
            cp_engine_destroy(eng);
            iap2_link_destroy(b.sess_iap);
            b.sess_iap = NULL;

            if (!g_stop) sleep(2);
        }
    }

    if (bt) bt_rfcomm_stop(bt);
    b.mixer_run = 0;
    pthread_join(b.th_mixer, NULL);
    aap_hu_stop(b.aa);
    pthread_mutex_destroy(&b.cp_mx);
    pthread_mutex_destroy(&b.mic_mx);
    app_log("=== aa2cp-u2ac exiting ===");
    if (g_logf) fclose(g_logf);
    return 0;
}
