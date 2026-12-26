#!/bin/sh
# Optional Boa CGI status/control script (strictly whitelisted query actions, zero eval).
# Install to /etc/boa/cgi-bin/aa2cp.cgi ONLY if you want the optional web dashboard.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin
printf "Content-Type: text/plain\r\nCache-Control: no-store\r\n\r\n"

case "$QUERY_STRING" in
    "auto=on")
        touch /root/.aa2cp_auto
        echo "Auto-Start enabled."
        ;;
    "auto=off")
        rm -f /root/.aa2cp_auto
        echo "Auto-Start disabled."
        ;;
    "stop=1")
        killall aa2cp-u2ac 2>/dev/null || true
        echo "Stopped aa2cp-u2ac."
        ;;
    "save=1")
        cp /tmp/aa2cp.log /root/last_aa2cp.log 2>/dev/null || true
        echo "Saved /root/last_aa2cp.log."
        ;;
    "run=hus")
        killall aa2cp-u2ac 2>/dev/null || true
        sleep 1
        nohup /root/aa2cp-u2ac --width 1280 --height 720 </dev/null >/tmp/aa2cp_stdout.log 2>&1 &
        sleep 1
        echo "Started aa2cp-u2ac."
        ;;
    "")
        ;;
    *)
        echo "Unknown action."
        exit 0
        ;;
esac

echo "Auto-Start: $([ -f /root/.aa2cp_auto ] && echo ON || echo OFF)"
echo "Running PID: $(pidof aa2cp-u2ac 2>/dev/null || echo none)"
echo "=== /tmp/aa2cp.log (last 80 lines) ==="
tail -n 80 /tmp/aa2cp.log 2>/dev/null || echo "(no log yet)"
