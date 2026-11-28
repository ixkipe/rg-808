#!/bin/sh
# RG-808 / RG-SMP installer - run on the device (Mustard Terminal / SSH)
# after scp-ing a port zip. Auto-detects which machine the zip contains.
# Usage: sh install.sh [path-to-port.zip]   (default: /tmp/rg808.zip)
# Zip layout (PortMaster ready-to-run): RG*.sh + rg(808|smp)/<files>
ZIP="${1:-/tmp/rg808.zip}"
[ -f "$ZIP" ] || { echo "no zip at $ZIP"; exit 1; }

# locate the card root that holds roms/ (muOS exposes /roms directly or under /storage/rom)
CARD=""
for base in / /storage/rom /mnt/mmc; do
  [ -d "$base/roms" ] && CARD="$base" && break
done
[ -n "$CARD" ] || { echo "could not find roms/ mount"; exit 1; }
echo "card root: $CARD"

TMP="/tmp/port-unpack.$$"
mkdir -p "$TMP"
unzip -o -q "$ZIP" -d "$TMP" 2>/dev/null || busybox unzip -o -q "$ZIP" -d "$TMP" || { echo "unzip failed"; exit 1; }
# detect the port folder and launcher the zip carries
PORT=""
for p in rg808 rgsmp; do
  [ -d "$TMP/$p" ] && PORT="$p" && break
done
LAUNCHER=""
for l in RG808.sh RGSMP.sh; do
  [ -f "$TMP/$l" ] && LAUNCHER="$l" && break
done
[ -n "$PORT" ] && [ -n "$LAUNCHER" ] || { echo "unexpected zip layout"; ls "$TMP"; exit 1; }

mkdir -p "$CARD/ports"
rm -rf "$CARD/ports/$PORT"
mv "$TMP/$PORT" "$CARD/ports/"
chmod +x "$CARD/ports/$PORT"/"$PORT".* 2>/dev/null
cp "$TMP/$LAUNCHER" "$CARD/ports/"

SHIMDIR="$CARD/roms/PORTS"; [ -d "$SHIMDIR" ] || SHIMDIR="$CARD/roms/Ports"
[ -d "$SHIMDIR" ] || { echo "no Ports menu folder in $CARD/roms"; ls "$CARD/roms"; }
cp "$TMP/$LAUNCHER" "$SHIMDIR/$LAUNCHER"
chmod +x "$SHIMDIR/$LAUNCHER" "$CARD/ports/$LAUNCHER" 2>/dev/null
rm -rf "$TMP"

echo "installed:"
ls -l "$CARD/ports/$PORT" | head -8
echo "shim: $SHIMDIR/$LAUNCHER"
echo "Launch '$LAUNCHER' from Explore Content > Ports (may need a library rescan or reboot)."
