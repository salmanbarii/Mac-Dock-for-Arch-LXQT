#!/usr/bin/env bash
#
# Remove MacDock and bring the LXQt panel back.  Your ~/.config/macdock/config
# and backups are kept so a later reinstall remembers your pinned apps.

set -euo pipefail

BIN_DIR="$HOME/.local/bin"
CONFIG_BASE="${XDG_CONFIG_HOME:-$HOME/.config}"
AUTO_DIR="$CONFIG_BASE/autostart"
BACKUP_DIR="$CONFIG_BASE/macdock/backup"

say()  { printf '\033[1;36m::\033[0m %s\n' "$*"; }

say "Stopping MacDock"
pkill -x macdock 2>/dev/null || true
sleep 0.6

rm -f "$AUTO_DIR/macdock.desktop"
rm -f "$BIN_DIR/macdock" "$BIN_DIR/macdock-autostart"

# Restore an earlier lxqt-panel.desktop if we had backed one up, otherwise
# remove the Hidden=true override so the system autostart entry works again.
if [ -f "$BACKUP_DIR/lxqt-panel.desktop.bak" ]; then
    cp "$BACKUP_DIR/lxqt-panel.desktop.bak" "$AUTO_DIR/lxqt-panel.desktop"
else
    rm -f "$AUTO_DIR/lxqt-panel.desktop"
fi

if [ -n "${DISPLAY:-}" ]; then
    say "Starting lxqt-panel"
    setsid lxqt-panel </dev/null >/dev/null 2>&1 &
    sleep 0.8
    if pgrep -x lxqt-panel >/dev/null 2>&1; then
        say "LXQt panel restored."
    else
        say "Autostart restored; lxqt-panel will be back at your next login."
    fi
else
    say "Autostart restored. LXQt panel will be back at your next login."
fi

say "MacDock uninstalled (config and logs were kept)."
