#!/bin/sh
# P105AP wall-clock persistence & opportunistic NTP sync (fake-hwclock style)
# - Restores saved UTC epoch if system clock is behind (keeps HTTPS TLS working pre-NTP)
# - Saves epoch at most every 30 min (or on SIGTERM/shutdown) to minimize flash writes
CLOCK_FILE="/var/lib/p105-clock"
PID_FILE="/run/p105-clock.pid"

save_clock() {
    NOW="$(date -u +%s 2>/dev/null || echo 0)"
    OLD="$(cat "$CLOCK_FILE" 2>/dev/null || echo 0)"
    if [ "$NOW" -gt "$OLD" ] 2>/dev/null; then
        mkdir -p "$(dirname "$CLOCK_FILE")"
        printf '%s\n' "$NOW" > "${CLOCK_FILE}.tmp" && mv "${CLOCK_FILE}.tmp" "$CLOCK_FILE"
    fi
}

restore_clock() {
    [ -r "$CLOCK_FILE" ] || return 0
    SAVED="$(cat "$CLOCK_FILE" 2>/dev/null || echo 0)"
    NOW="$(date -u +%s 2>/dev/null || echo 0)"
    if [ "$SAVED" -gt "$NOW" ] 2>/dev/null; then
        date -u -s "@$SAVED" >/dev/null 2>&1 || true
    fi
}

try_ntp() {
    if command -v ntpd >/dev/null 2>&1 && ip route 2>/dev/null | grep -q '^default'; then
        if ntpd -n -q -p pool.ntp.org >/dev/null 2>&1; then
            save_clock
            return 0
        fi
    fi
    return 1
}

case "${1:-daemon}" in
    save)
        save_clock
        ;;
    restore)
        restore_clock
        ;;
    sync)
        restore_clock
        try_ntp || true
        ;;
    daemon)
        restore_clock
        if [ -f "$PID_FILE" ] && kill -0 "$(cat "$PID_FILE" 2>/dev/null)" 2>/dev/null; then
            exit 0
        fi
        echo "$$" > "$PID_FILE"
        trap 'save_clock; rm -f "$PID_FILE"; exit 0' TERM INT
        try_ntp || true
        while true; do
            sleep 1800 &
            wait $! || break
            try_ntp || save_clock
        done
        ;;
esac
