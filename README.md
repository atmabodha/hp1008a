# HP Laser 1008a Native macOS Driver (SPL3 / QPDL v3)

A 100% native Apple Silicon macOS CUPS printer driver for the **HP Laser 1003 / 1006 / 1008 (a/w)** USB laser printers (`03f0:069e`).

Zero Docker, zero VM, zero Python runtime dependencies, zero Homebrew runtime libraries, and works with **System Integrity Protection (SIP) enabled**.

## Architecture

```
macOS App (Cmd+P)
  -> CUPS cgpdftoraster (PDF -> CUPS Raster)
  -> /usr/local/libexec/hp1008/rastertohp1008 (CUPS Raster -> SPL3 / QPDL v3 + Algo 0x11)
  -> CUPS socket://127.0.0.1:9108
  -> /usr/local/libexec/hp1008/hp1008-usbd (Root LaunchDaemon, Apple IOKit)
     - Seizes USB device 03f0:069e
     - Forces Interface 0 to Alt 0 (7/1/2 classic raw printing, away from 7/1/4 IPP-over-USB)
     - Streams raw SPL3 bytes to Bulk OUT endpoint
  -> HP Laser 1008a
```

## Build & Verify

```bash
make all
make check
make test
./build/hp1008-usbd --probe
```

## Install

```bash
sudo ./scripts/install.sh
```

This will:
1. Install code-signed binaries into `/usr/local/libexec/hp1008/`.
2. Install the validated PPD into `/Library/Printers/PPDs/Contents/Resources/HP-Laser-1008a.ppd`.
3. Disable macOS's conflicting per-device `ippusbd` service for the HP Laser 1008a (which otherwise locks the printer in IPP-over-USB mode).
4. Install and start the loopback-only LaunchDaemon `/Library/LaunchDaemons/local.hp1008.usbd.plist` (`127.0.0.1:9108`).
5. Register the CUPS printer queue **`HP_Laser_1008a`** ("HP Laser 1008a").

## Test Print

Print from any macOS application using `Cmd+P` and selecting **HP Laser 1008a**, or from Terminal:

```bash
lp -d HP_Laser_1008a /etc/hosts
```

## Troubleshooting

- Queue paused with "USB send failed": connect and switch on the printer, then run `cupsenable HP_Laser_1008a`. The job is kept and prints again from the first page.
- Check daemon logs: `tail -f /var/log/hp1008-usbd.log`
- Check USB device state: `./build/hp1008-usbd --probe`
- Check CUPS queue status: `lpstat -p HP_Laser_1008a -l`
- If macOS re-enables `ippusbd` after an OS update: `sudo ./scripts/disable-ippusb.sh && cupsenable HP_Laser_1008a`

## Uninstall

```bash
sudo ./scripts/uninstall.sh
```
