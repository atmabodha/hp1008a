#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

LIBEXEC_DIR="/usr/local/libexec/hp1008"
PPD_DEST="/Library/Printers/PPDs/Contents/Resources/HP-Laser-1008a.ppd"
PLIST_DEST="/Library/LaunchDaemons/local.hp1008.usbd.plist"
QUEUE_NAME="HP_Laser_1008a"

if [[ $EUID -ne 0 ]]; then
    exec sudo "$0" "$@"
fi

echo "Removing CUPS printer queue '$QUEUE_NAME'..."
lpadmin -x "$QUEUE_NAME" 2>/dev/null || true

echo "Stopping and removing LaunchDaemon..."
launchctl bootout system/local.hp1008.usbd 2>/dev/null || true
rm -f "$PLIST_DEST"

echo "Removing installed binaries and PPD..."
rm -rf "$LIBEXEC_DIR"
rm -f "$PPD_DEST"

echo "Re-enabling macOS ippusbd services..."
bash "$ROOT_DIR/scripts/disable-ippusb.sh" --undo || true

echo "Uninstall complete."
