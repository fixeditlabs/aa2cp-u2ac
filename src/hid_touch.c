#include "hid_touch.h"

#include <string.h>
#include <time.h>

void hid_touch_init(hid_touch *ht) {
    memset(ht, 0, sizeof *ht);
}

static uint64_t hid_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int64_t read_signed(const uint8_t *p, int sz) {
    if (sz == 1) return (int8_t)p[0];
    if (sz == 2) return (int16_t)(p[0] | ((uint16_t)p[1] << 8));
    if (sz == 4) return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                  ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
    return 0;
}

static uint32_t read_unsigned(const uint8_t *p, int sz) {
    uint32_t v = 0;
    for (int i = 0; i < sz; i++) v |= (uint32_t)p[i] << (8 * i);
    return v;
}

static int map_consumer_usage(uint32_t page, uint32_t u) {
    if (page == 0x0C) { // Consumer Control
        switch (u) {
            case 0xB5: return 87;  // KEYCODE_MEDIA_NEXT
            case 0xB6: return 88;  // KEYCODE_MEDIA_PREVIOUS
            case 0xB0:
            case 0xCD: return 85;  // KEYCODE_MEDIA_PLAY_PAUSE
            case 0xB7: return 86;  // KEYCODE_MEDIA_STOP
            case 0x224: return 4;  // KEYCODE_BACK (AC Back)
            case 0x223: return 3;  // KEYCODE_HOME (AC Home)
            case 0x221: return 84; // KEYCODE_SEARCH / Voice
            default: return 0;
        }
    }
    return 0;
}

static void copy_uuid_token(char *dst, size_t cap, const char *src) {
    if (!src) { dst[0] = 0; return; }
    size_t n = 0;
    while (src[n] && src[n] != '\n' && n + 1 < cap) { dst[n] = src[n]; n++; }
    dst[n] = 0;
}

int hid_touch_parse_desc(hid_touch *ht, const char *uuid, const uint8_t *desc, size_t len) {
    uint32_t usage_page = 0;
    int64_t log_min = 0, log_max = 0;
    int rep_size = 0, rep_count = 0;
    uint8_t cur_rep_id = 0;
    int uses_rep_id = 0;
    int bit_off = 0;

    uint32_t usages[64];
    int n_usages = 0;
    uint32_t umin = 0, umax = 0;
    int has_range = 0;

    int found_x = 0, found_y = 0, found_tip = 0;
    int tip_off = 0, tip_sz = 0, x_off = 0, x_sz = 0, y_off = 0, y_sz = 0;
    int64_t x_min = 0, x_max = 0, y_min = 0, y_max = 0;
    uint8_t ptr_rep_id = 0;
    int added_btns = 0;

    size_t i = 0;
    while (i < len) {
        uint8_t b = desc[i++];
        if (b == 0xFE) {
            if (i + 2 > len) break;
            i += 2 + desc[i];
            continue;
        }
        int sz = b & 3;
        if (sz == 3) sz = 4;
        int type = (b >> 2) & 3;
        int tag  = (b >> 4) & 0x0F;
        if (i + (size_t)sz > len) break;
        const uint8_t *dp = desc + i;
        i += (size_t)sz;

        if (type == 1) { // Global
            switch (tag) {
                case 0: usage_page = read_unsigned(dp, sz); break;
                case 1: log_min = read_signed(dp, sz); break;
                case 2: log_max = read_signed(dp, sz); break;
                case 7: rep_size = (int)read_unsigned(dp, sz); break;
                case 8:
                    cur_rep_id = (uint8_t)read_unsigned(dp, sz);
                    uses_rep_id = 1;
                    bit_off = 8;
                    break;
                case 9: rep_count = (int)read_unsigned(dp, sz); break;
                default: break;
            }
        } else if (type == 2) { // Local
            if (tag == 0 && n_usages < 64) {
                usages[n_usages++] = read_unsigned(dp, sz);
            } else if (tag == 1) {
                umin = read_unsigned(dp, sz); has_range = 1;
            } else if (tag == 2) {
                umax = read_unsigned(dp, sz); has_range = 1;
            }
        } else if (type == 0) { // Main
            if (tag == 8) { // Input
                uint32_t flags = read_unsigned(dp, sz);
                int is_const = (flags & 1) != 0;
                if (!is_const) {
                    for (int c = 0; c < rep_count; c++) {
                        uint32_t u = 0;
                        if (has_range) {
                            u = umin + (uint32_t)c;
                            if (u > umax) u = umax;
                        } else if (n_usages > 0) {
                            u = usages[c < n_usages ? c : n_usages - 1];
                        }
                        if (usage_page == 0x0D && u == 0x42 && !found_tip) {
                            tip_off = bit_off; tip_sz = rep_size;
                            ptr_rep_id = cur_rep_id; found_tip = 1;
                        } else if (usage_page == 0x01 && u == 0x30 && log_min >= 0 && log_max > 1 && !found_x) {
                            x_off = bit_off; x_sz = rep_size;
                            x_min = log_min; x_max = log_max;
                            ptr_rep_id = cur_rep_id; found_x = 1;
                        } else if (usage_page == 0x01 && u == 0x31 && log_min >= 0 && log_max > 1 && !found_y) {
                            y_off = bit_off; y_sz = rep_size;
                            y_min = log_min; y_max = log_max;
                            ptr_rep_id = cur_rep_id; found_y = 1;
                        } else if (rep_size == 1 && ht->n_btns < HID_MAX_BTNS) {
                            int kc = map_consumer_usage(usage_page, u);
                            if (kc > 0) {
                                hid_btn_field *bf = &ht->btns[ht->n_btns++];
                                bf->report_id = cur_rep_id;
                                bf->bit_off = bit_off;
                                bf->usage_page = usage_page;
                                bf->usage = u;
                                bf->android_keycode = kc;
                                bf->was_down = 0;
                                ht->btn_uses_report_id = uses_rep_id;
                                added_btns++;
                            }
                        }
                        bit_off += rep_size;
                    }
                } else {
                    bit_off += rep_size * rep_count;
                }
            }
            n_usages = 0;
            has_range = 0;
        }
    }

    if (found_x && found_y) {
        ht->valid = 1;
        copy_uuid_token(ht->touch_uuid, sizeof ht->touch_uuid, uuid);
        ht->uses_report_id = uses_rep_id;
        ht->report_id = ptr_rep_id;
        ht->tip_bit_off = tip_off; ht->tip_bit_sz = tip_sz;
        ht->x_bit_off = x_off; ht->x_bit_sz = x_sz; ht->x_min = x_min; ht->x_max = x_max;
        ht->y_bit_off = y_off; ht->y_bit_sz = y_sz; ht->y_min = y_min; ht->y_max = y_max;
        return 1;
    }
    if (added_btns > 0) {
        copy_uuid_token(ht->btn_uuid, sizeof ht->btn_uuid, uuid);
        return 2;
    }
    return 0;
}

static uint64_t extract_bits(const uint8_t *buf, size_t len, int bit_off, int bit_sz) {
    if (bit_sz <= 0 || bit_sz > 32) return 0;
    uint64_t val = 0;
    for (int i = 0; i < bit_sz; i++) {
        int bo = bit_off + i;
        size_t byte_idx = (size_t)(bo >> 3);
        int bit_idx = bo & 7;
        if (byte_idx < len && ((buf[byte_idx] >> bit_idx) & 1)) {
            val |= (1ULL << i);
        }
    }
    return val;
}

int hid_touch_decode(hid_touch *ht, const char *uuid, const uint8_t *report, size_t len,
                     float *nx_out, float *ny_out, int *action_out) {
    if (!ht || !report || len < 4) return 0;
    if (ht->touch_uuid[0] && uuid && uuid[0] && strcmp(ht->touch_uuid, uuid) != 0) return 0;

    int down = 0;
    float nx = 0.0f, ny = 0.0f;

    if (ht->valid) {
        if (ht->uses_report_id && report[0] != ht->report_id) return 0;
        if (ht->tip_bit_sz > 0) {
            down = extract_bits(report, len, ht->tip_bit_off, ht->tip_bit_sz) != 0;
        } else {
            down = (report[ht->uses_report_id ? 1 : 0] & 1) != 0;
        }
        int64_t rx = (int64_t)extract_bits(report, len, ht->x_bit_off, ht->x_bit_sz);
        int64_t ry = (int64_t)extract_bits(report, len, ht->y_bit_off, ht->y_bit_sz);
        nx = (ht->x_max > ht->x_min) ? (float)(rx - ht->x_min) / (float)(ht->x_max - ht->x_min) : 0.0f;
        ny = (ht->y_max > ht->y_min) ? (float)(ry - ht->y_min) / (float)(ht->y_max - ht->y_min) : 0.0f;
    } else {
        if (len < 5) return 0;
        down = (report[0] & 1) != 0;
        uint16_t rx = (uint16_t)(report[1] | ((uint16_t)report[2] << 8));
        uint16_t ry = (uint16_t)(report[3] | ((uint16_t)report[4] << 8));
        nx = (float)rx / 32767.0f;
        ny = (float)ry / 32767.0f;
    }

    if (nx < 0.0f) nx = 0.0f; if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f; if (ny > 1.0f) ny = 1.0f;

    int action;
    if (down && !ht->was_down) action = 0;
    else if (down) action = 2;
    else if (ht->was_down) action = 1;
    else return 0;

    ht->was_down = down;
    *nx_out = nx;
    *ny_out = ny;
    *action_out = action;
    return 1;
}

int hid_touch_decode_button(hid_touch *ht, const char *uuid, const uint8_t *report, size_t len) {
    if (!ht || !report || len == 0 || ht->n_btns == 0) return 0;
    if (ht->btn_uuid[0] && uuid && uuid[0] && strcmp(ht->btn_uuid, uuid) != 0) return 0;
    uint64_t now = hid_now_ms();
    int triggered = 0;
    for (int i = 0; i < ht->n_btns; i++) {
        hid_btn_field *bf = &ht->btns[i];
        if (ht->btn_uses_report_id && report[0] != bf->report_id) continue;
        int down = extract_bits(report, len, bf->bit_off, 1) != 0;
        int was = bf->was_down;
        bf->was_down = down;
        if (down && !was) {
            if (bf->android_keycode == ht->last_keycode && now - ht->last_key_ms < 300) {
                continue; // 300ms debounce
            }
            ht->last_keycode = bf->android_keycode;
            ht->last_key_ms = now;
            triggered = bf->android_keycode;
        }
    }
    return triggered;
}
