#!/bin/bash
set -euo pipefail

# disable-ippusb.sh
# Disables (or re-enables with --undo) macOS's automatic per-device ippusbd
# bridge for HP Laser 1003/1006/1008 printers so the printer stays on USB
# Interface 0 Alt 0 (classic raw 7/1/2) instead of being exclusively seized
# in Alt 1 (IPP-over-USB 7/1/4).

UNDO=0
if [[ "${1:-}" == "--undo" ]]; then
    UNDO=1
fi

if [[ $EUID -ne 0 ]]; then
    echo "Please run as root (sudo $0 $*)" >&2
    exit 1
fi

# Print the full ippusb label found on each input line. Labels contain spaces
# (e.g. "com.apple.print.ippusb.HP Inc..HP Laser 1008a.SERIAL"), so take the
# whole quoted string, or everything to the end of an unquoted line.
extract_labels() {
    sed -n \
        -e 's/.*"\(com\.apple\.print\.ippusb\.[^"]*\)".*/\1/p' -e t \
        -e 's/.*\(com\.apple\.print\.ippusb\..*[^[:space:]]\)[[:space:]]*$/\1/p'
}

# Find matching launchd labels in the system domain
LABELS=()
while IFS= read -r line; do
    if [[ -n "$line" ]]; then
        LABELS+=("$line")
    fi
done < <(
    {
        launchctl list 2>/dev/null || true
        launchctl print system 2>/dev/null || true
        launchctl print-disabled system 2>/dev/null || true
    } | extract_labels | grep -E 'HP.*Laser.*100[368]' | sort -u || true
)

# Also derive expected label from any running ippusbd process for HP Laser 100x
PIDS=()
while IFS= read -r pid; do
    [[ -n "$pid" ]] && PIDS+=("$pid")
done < <(pgrep -f '/usr/libexec/ippusbd.*100[368]' || true)

if [[ $UNDO -eq 1 ]]; then
    echo "Re-enabling macOS ippusb services for HP Laser 100x..."
    for lbl in "${LABELS[@]:-}"; do
        [[ -z "$lbl" ]] && continue
        echo "  launchctl enable system/$lbl"
        launchctl enable "system/$lbl" 2>/dev/null || true
    done
    exit 0
fi

echo "Disabling conflicting macOS ippusbd services for HP Laser 100x..."
for lbl in "${LABELS[@]:-}"; do
    [[ -z "$lbl" ]] && continue
    echo "  Disabling system/$lbl"
    launchctl disable "system/$lbl" 2>/dev/null || true
    launchctl bootout "system/$lbl" 2>/dev/null || true
done

for pid in "${PIDS[@]:-}"; do
    [[ -z "$pid" ]] && continue
    # Inspect procinfo to discover exact dynamic launchd label before killing
    DYN_LBL=$(launchctl procinfo "$pid" 2>/dev/null | extract_labels | head -n 1 || true)
    if [[ -n "$DYN_LBL" && "$DYN_LBL" == com.apple.print.ippusb.* ]]; then
        echo "  Disabling dynamic service system/$DYN_LBL (pid $pid)"
        launchctl disable "system/$DYN_LBL" 2>/dev/null || true
        launchctl bootout "system/$DYN_LBL" 2>/dev/null || true
    fi
    if kill -0 "$pid" 2>/dev/null; then
        echo "  Terminating ippusbd pid $pid"
        kill "$pid" 2>/dev/null || true
    fi
done

sleep 1
# Double check if any HP 100x ippusbd remains
if pgrep -f '/usr/libexec/ippusbd.*100[368]' >/dev/null 2>&1; then
    pkill -9 -f '/usr/libexec/ippusbd.*100[368]' || true
fi

echo "Done disabling conflicting ippusbd."
