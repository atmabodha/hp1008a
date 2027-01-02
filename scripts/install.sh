#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

LIBEXEC_DIR="/usr/local/libexec/hp1008"
PPD_DEST="/Library/Printers/PPDs/Contents/Resources/HP-Laser-1008a.ppd"
PLIST_DEST="/Library/LaunchDaemons/local.hp1008.usbd.plist"
QUEUE_NAME="HP_Laser_1008a"
PORT="9108"

if [[ ! -x "$ROOT_DIR/build/rastertohp1008" || ! -x "$ROOT_DIR/build/hp1008-usbd" ]]; then
    echo "Building native binaries..."
    make -C "$ROOT_DIR" all
fi

echo "Validating PPD syntax..."
cupstestppd -W filters -q "$ROOT_DIR/ppd/hp-laser-1008a.ppd"

if [[ $EUID -ne 0 ]]; then
    echo "Root privileges are required to install into /usr/local, /Library/Printers, /Library/LaunchDaemons, and CUPS."
    exec sudo "$0" "$@"
fi

echo "Installing binaries to $LIBEXEC_DIR..."
mkdir -p "$LIBEXEC_DIR"
chown root:wheel /usr/local /usr/local/libexec "$LIBEXEC_DIR" 2>/dev/null || true
chmod 755 "$LIBEXEC_DIR"

install -o root -g wheel -m 755 "$ROOT_DIR/build/rastertohp1008" "$LIBEXEC_DIR/rastertohp1008"
install -o root -g wheel -m 755 "$ROOT_DIR/build/hp1008-usbd" "$LIBEXEC_DIR/hp1008-usbd"
codesign --force --sign - "$LIBEXEC_DIR/rastertohp1008"
codesign --force --sign - "$LIBEXEC_DIR/hp1008-usbd"

echo "Installing PPD to $PPD_DEST..."
mkdir -p "$(dirname "$PPD_DEST")"
install -o root -g wheel -m 644 "$ROOT_DIR/ppd/hp-laser-1008a.ppd" "$PPD_DEST"
cupstestppd "$PPD_DEST"

echo "Disabling conflicting macOS ippusbd for HP Laser 1008a..."
bash "$ROOT_DIR/scripts/disable-ippusb.sh"

echo "Installing LaunchDaemon to $PLIST_DEST..."
launchctl bootout system/local.hp1008.usbd 2>/dev/null || true
# Wait for the old daemon to exit; bootstrap fails while it is still stopping.
for _ in {1..30}; do
    launchctl print system/local.hp1008.usbd >/dev/null 2>&1 || break
    sleep 1
done
install -o root -g wheel -m 644 "$ROOT_DIR/launchd/local.hp1008.usbd.plist" "$PLIST_DEST"
launchctl bootstrap system "$PLIST_DEST"
launchctl kickstart -k system/local.hp1008.usbd 2>/dev/null || true

echo "Registering CUPS printer queue '$QUEUE_NAME'..."
lpadmin -p "$QUEUE_NAME" \
    -E \
    -v "socket://127.0.0.1:${PORT}" \
    -P "$PPD_DEST" \
    -D "HP Laser 1008a" \
    -L "USB" \
    -o printer-is-shared=false \
    -o PageSize=A4

cupsenable "$QUEUE_NAME"
cupsaccept "$QUEUE_NAME"

# Set as default only if no default printer is currently configured
if ! lpstat -d 2>/dev/null | grep -q "system default destination:"; then
    lpoptions -d "$QUEUE_NAME" 2>/dev/null || true
    lpadmin -d "$QUEUE_NAME" 2>/dev/null || true
fi

echo ""
echo "Installation complete!"
echo "  Printer queue : $QUEUE_NAME (HP Laser 1008a)"
echo "  Filter        : $LIBEXEC_DIR/rastertohp1008"
echo "  USB daemon    : $LIBEXEC_DIR/hp1008-usbd (127.0.0.1:$PORT)"
echo "  Daemon log    : /var/log/hp1008-usbd.log"
echo ""
echo "You can now print from any macOS app with Cmd+P, or test via:"
echo "  lp -d $QUEUE_NAME /etc/hosts"
