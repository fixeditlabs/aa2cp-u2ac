#ifndef BT_RFCOMM_H
#define BT_RFCOMM_H

#include <stdint.h>

typedef void (*bt_log_fn)(void *ctx, const char *line);

typedef struct bt_rfcomm bt_rfcomm;

// Watches /dev/rfcomm0 (created by U2AC's bluetoothDaemon when phone connects to AAP service)
// and completes the Wireless Android Auto Wi-Fi bootstrap (WifiStartRequest / WifiInfoResponse).
// Also automatically triggers HFP reconnect via hfpd D-Bus for paired Android devices in /etc/riddle.conf
// whenever no AA session is active.
bt_rfcomm *bt_rfcomm_start(const char *ip, uint16_t port,
                           const char *ssid, const char *psk, const char *bssid,
                           const volatile int *aa_connected,
                           bt_log_fn log_fn, void *ctx);
void bt_rfcomm_stop(bt_rfcomm *bt);

#endif
