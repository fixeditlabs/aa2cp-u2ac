#ifndef AAP_HU_H
#define AAP_HU_H

#include <stddef.h>
#include <stdint.h>

typedef struct aap_hu aap_hu;

typedef struct {
    void *ctx;
    void (*on_video)(void *ctx, const uint8_t *annex_b, size_t len, int is_config);
    void (*on_audio)(void *ctx, int type, const uint8_t *pcm, size_t len);
    void (*on_mic)(void *ctx, int open);
    void (*on_connected)(void *ctx, int connected);
    void (*on_log)(void *ctx, const char *line);
} aap_hu_callbacks;

typedef struct {
    const char *pem_path;        // path to aa_hu.pem
    const char *connect_host;    // NULL = listen on 0.0.0.0:port; non-NULL = connect to host:port
    uint16_t    port;            // default 5277
    int         width;           // e.g. 1280 or 800
    int         height;          // e.g. 720 or 480
    int         fps;             // 30 or 60
    int         dpi;             // e.g. 160
    int         rhd;             // 1 = Right-Hand Drive, 0 = Left-Hand Drive
} aap_hu_config;

aap_hu *aap_hu_start(const aap_hu_config *cfg, const aap_hu_callbacks *cb);
void    aap_hu_stop(aap_hu *hu);

// action: 0 = DOWN, 1 = UP, 2 = MOVE
void    aap_hu_touch(aap_hu *hu, int x, int y, int action);
void    aap_hu_key(aap_hu *hu, int keycode, int down);
void    aap_hu_mic_push(aap_hu *hu, const uint8_t *pcm16k, size_t len);
void    aap_hu_request_keyframe(aap_hu *hu);
void    aap_hu_set_night(aap_hu *hu, int on);

#endif
