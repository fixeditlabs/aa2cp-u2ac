#pragma once

typedef void (*bt_hfp_log_fn)(void *ctx, const char *line);

// Load all paired Bluetooth MAC addresses from /etc/riddle.conf
// (LastConnectedDevice first, then DevList entries, deduplicated).
// Returns number of MACs loaded (up to max_macs).
int bt_hfp_load_paired_macs(char macs[][18], int max_macs);

// Initiate an outbound Bluetooth HFP Hands-Free Profile connection to `mac`
// via hfpd's D-Bus API (/var/run/dbus/system_bus_socket -> net.sf.nohands.hfpd).
// Returns 0 on D-Bus call success, < 0 on error.
int bt_hfp_connect_mac(const char *mac, bt_hfp_log_fn log_fn, void *ctx);
