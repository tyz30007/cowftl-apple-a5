#!/bin/sh
# Hardened launcher for Badwolf on P105AP:
# - Drops root to unprivileged "browser" user (zero access to /dev/mtd*, /dev/cowftl0, /root)
# - Exposes ONLY the Wayland socket inside /tmp/xdg-browser so WebKit2GTK's bwrap sandbox
#   bind-mounts $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY cleanly without needing /tmp/xdg-0 access
# - Enables WebKit2GTK bwrap + seccomp sandbox automatically when CONFIG_USER_NS=y
# - Defaults to DuckDuckGo HTML search page when opened with no URL
export WEBKIT_DISABLE_DMABUF_RENDERER=1
export WEBKIT_DISABLE_COMPOSITING_MODE=1
export GDK_BACKEND=wayland

# If wlan0 isn't connected yet but a saved network exists, bring Wi-Fi up in background
if [ "$(id -u)" = "0" ] && ! ip -4 addr show dev wlan0 2>/dev/null | grep -q 'inet '; then
    if ls /etc/wifi/networks/*.conf >/dev/null 2>&1 && command -v wifi >/dev/null 2>&1; then
        wifi up >/tmp/wifi-auto.log 2>&1 &
    fi
fi

if [ ! -r /proc/sys/user/max_user_namespaces ] || [ "$(cat /proc/sys/user/max_user_namespaces 2>/dev/null)" = "0" ]; then
    export WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS=1
else
    unset WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS
fi

# Keep /mnt/cowftl headroom healthy: trim WebKit disk cache if > 6 MiB
if [ "$(id -u)" = "0" ] && [ -d /home/browser/.cache ]; then
    cache_kb=$(du -sk /home/browser/.cache 2>/dev/null | awk '{print $1}')
    if [ "${cache_kb:-0}" -gt 6144 ]; then
        rm -rf /home/browser/.cache/webkitgtk /home/browser/.cache/badwolf 2>/dev/null || true
    fi
fi

# Open instant local themed Omarchy start page (with DuckDuckGo HTML search) when launched with no URL
if [ $# -eq 0 ]; then
    if [ -f /home/browser/.config/badwolf/startpage.html ]; then
        set -- "file:///home/browser/.config/badwolf/startpage.html"
    else
        set -- "https://html.duckduckgo.com/html"
    fi
fi

if [ "$(id -u)" = "0" ] && id browser >/dev/null 2>&1; then
    WDIR="${XDG_RUNTIME_DIR:-/tmp/xdg-0}"
    WNAME="${WAYLAND_DISPLAY:-wayland-0}"
    case "$WNAME" in
        /*) WSOCK="$WNAME"; WBASE="$(basename "$WNAME")" ;;
        *)  WSOCK="$WDIR/$WNAME"; WBASE="$WNAME" ;;
    esac
    B_XDG=/tmp/xdg-browser
    mkdir -p "$B_XDG"
    chown browser:browser "$B_XDG"
    chmod 700 "$B_XDG"
    if [ -S "$WSOCK" ]; then
        chgrp browser "$WSOCK" 2>/dev/null || true
        chmod 660 "$WSOCK" 2>/dev/null || true
        rm -f "$B_XDG/$WBASE"
        if ln "$WSOCK" "$B_XDG/$WBASE" 2>/dev/null; then
            export WAYLAND_DISPLAY="$WBASE"
        else
            chgrp browser "$WDIR" 2>/dev/null || true
            chmod 750 "$WDIR" 2>/dev/null || true
            export WAYLAND_DISPLAY="$WSOCK"
        fi
    fi
    export HOME=/home/browser USER=browser LOGNAME=browser
    export XDG_RUNTIME_DIR="$B_XDG"
    exec /bin/su -s /bin/sh browser -c 'exec /usr/bin/badwolf "$@"' -- badwolf "$@"
fi
exec /usr/bin/badwolf "$@"
