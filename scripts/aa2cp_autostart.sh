#!/bin/sh
# aa2cp_autostart.sh — Boot watchdog for aa2cp-u2ac on CarlinKit 5.0 (U2AC35800)
# Licensed under GPL-3.0 (FixedItLabs)
export PATH=/sbin:/usr/sbin:/bin:/usr/bin

# Wait until stock bluetoothDaemon has registered AAP and fakeiOSDevice is running
i=0
while [ $i -lt 40 ]; do
    if grep -q "Bluetooth StartListen AAP" /tmp/ttyLog 2>/dev/null && pidof fakeiOSDevice >/dev/null 2>&1; then
        break
    fi
    usleep 500000 2>/dev/null || sleep 1
    i=$((i + 1))
done

while true; do
    if [ -f /root/.aa2cp_auto ]; then
        for p in $(pidof ARMadb-driver 2>/dev/null); do
            kill -STOP "$p" 2>/dev/null || true
        done
        hciconfig hci0 piscan 2>/dev/null || true
        if ! pidof aa2cp-u2ac >/dev/null 2>&1; then
            nohup /root/aa2cp-u2ac --width 1280 --height 720 </dev/null >/tmp/aa2cp_stdout.log 2>&1 &
        fi
        if ifconfig usb0 >/dev/null 2>&1; then
            cp /tmp/aa2cp.log /root/last_aa2cp.log 2>/dev/null || true
        fi
    fi
    sleep 4
done
