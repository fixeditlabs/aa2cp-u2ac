#ifndef HID_TOUCH_H
#define HID_TOUCH_H

#include <stddef.h>
#include <stdint.h>

#define HID_MAX_BTNS 32

typedef struct {
    uint8_t report_id;
    int bit_off;
    uint32_t usage_page;
    uint32_t usage;
    int android_keycode;
    int was_down;
} hid_btn_field;

typedef struct {
    int valid;
    char touch_uuid[64];
    int uses_report_id;
    uint8_t report_id;
    int tip_bit_off, tip_bit_sz;
    int x_bit_off, x_bit_sz; int64_t x_min, x_max;
    int y_bit_off, y_bit_sz; int64_t y_min, y_max;
    int was_down;

    // Steering-wheel / panel buttons (Consumer Control 0x0C etc.)
    char btn_uuid[64];
    hid_btn_field btns[HID_MAX_BTNS];
    int n_btns;
    int btn_uses_report_id;
    uint64_t last_key_ms;
    int last_keycode;
} hid_touch;

void hid_touch_init(hid_touch *ht);
// Parse a USB HID report descriptor; returns 1 if touchscreen found, 2 if buttons found, 0 otherwise.
int  hid_touch_parse_desc(hid_touch *ht, const char *uuid, const uint8_t *desc, size_t len);
// Decode a CarPlay HID report into normalized [0..1] (nx, ny) and action (0=DOWN, 1=UP, 2=MOVE).
int  hid_touch_decode(hid_touch *ht, const char *uuid, const uint8_t *report, size_t len,
                      float *nx_out, float *ny_out, int *action_out);
// Check if a CarPlay HID report triggered a steering-wheel media/back button press; returns Android keycode or 0.
int  hid_touch_decode_button(hid_touch *ht, const char *uuid, const uint8_t *report, size_t len);

#endif
