#ifndef IAP2_LINK_H
#define IAP2_LINK_H

#include <stddef.h>
#include <stdint.h>

typedef void (*iap2_send_fn)(void *ctx, const uint8_t *data, size_t len, const char *label);
typedef void (*iap2_ready_fn)(void *ctx);
typedef void (*iap2_log_fn)(void *ctx, const char *line);

typedef struct iap2_link iap2_link;

iap2_link *iap2_link_create(const char *tag, iap2_send_fn send_fn, iap2_ready_fn ready_fn,
                            iap2_log_fn log_fn, void *ctx);
void       iap2_link_destroy(iap2_link *l);
void       iap2_link_feed(iap2_link *l, const uint8_t *data, size_t len);
void       iap2_link_tick(iap2_link *l); // call ~every 200ms for retransmits
int        iap2_link_is_ready(const iap2_link *l);

#endif
