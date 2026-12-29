#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# install.sh install <path of the built sheng-sleepd> [options] | remove | status    run on the tablet as root
# Puts automatic sleep in place of org.unixnu.desktop-awake (caffeinate, which keeps the tablet awake for good).
# "remove" brings that back. Simplified from OPPO Pad Mini's opd-sleepd/install.sh.
L=org.unixnu.sheng-sleepd
OLD=org.unixnu.desktop-awake
PLIST=/Library/LaunchDaemons/$L.plist
B=/usr/local/libexec/sheng-sleepd
LOG=/var/log/sheng-sleepd.log

[ "$(id -u)" = 0 ] || { echo "needs root" >&2; exit 1; }
launchctl=/bin/launchctl
plutil=/usr/bin/plutil

xml_escape() { printf '%s' "$1" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g'; }

case "${1:-}" in
install)
    shift
    [ $# -ge 1 ] || { echo "usage: install.sh install <built sheng-sleepd> [options]" >&2; exit 2; }
    src="$1"
    [ -f "$src" ] && [ -x "$src" ] && [ ! -L "$src" ] || { echo "no executable file at $src" >&2; exit 1; }
    [ "$src" -ef "$B" ] && { echo "give the built program, not the installed one" >&2; exit 1; }
    shift
    /usr/bin/install -m 755 -o root -g wheel "$src" "$B.new" || exit 1
    args="<string>$B</string>"
    for a in "$@"; do args="$args<string>$(xml_escape "$a")</string>"; done
    mkdir -p /Library/LaunchDaemons
    cat > "$PLIST.new" <<X
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$L</string>
<key>ProgramArguments</key><array>$args</array>
<key>RunAtLoad</key><true/><key>KeepAlive</key><true/><key>ThrottleInterval</key><integer>30</integer>
<key>StandardOutPath</key><string>$LOG</string><key>StandardErrorPath</key><string>$LOG</string>
</dict></plist>
X
    chown root:wheel "$PLIST.new" && chmod 644 "$PLIST.new" && "$plutil" -lint "$PLIST.new" >/dev/null || {
        rm -f "$PLIST.new" "$B.new"; echo "invalid job plist" >&2; exit 1;
    }
    "$launchctl" bootout "system/$OLD" 2>/dev/null || true
    "$launchctl" disable "system/$OLD" 2>/dev/null || true
    "$launchctl" bootout "system/$L" 2>/dev/null || true
    mv -f "$B.new" "$B" && mv -f "$PLIST.new" "$PLIST" || { echo "could not install" >&2; exit 1; }
    "$launchctl" enable "system/$L" 2>/dev/null || true
    "$launchctl" bootstrap system "$PLIST" || { echo "could not bootstrap service" >&2; exit 1; }
    echo "automatic sleep is on"
    ;;
remove)
    "$launchctl" bootout "system/$L" 2>/dev/null || true
    rm -f "$PLIST" "$B" "$PLIST.new" "$B.new"
    "$launchctl" enable "system/$OLD" 2>/dev/null || true
    "$launchctl" kickstart -k "system/$OLD" 2>/dev/null || true
    echo "automatic sleep is off, the tablet stays awake as before"
    ;;
status)
    "$launchctl" print "system/$L" 2>/dev/null | grep -E 'state =|pid =' | head -2 || true
    tail -12 "$LOG" 2>/dev/null || true
    ;;
*)
    echo "usage: install.sh install <built sheng-sleepd> [options] | remove | status" >&2
    exit 2
    ;;
esac
