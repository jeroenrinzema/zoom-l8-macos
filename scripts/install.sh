#!/bin/bash
# Install (or update) the zoom-l8-macos Core Audio driver. Needs administrator rights.
# Zoom's own driver is left untouched. Restarting coreaudiod briefly interrupts all audio.
set -euo pipefail
cd "$(dirname "$0")/.."
SRC=build/ZoomL8.driver
DST=/Library/Audio/Plug-Ins/HAL/ZoomL8.driver
BACKUP_DIR=/Library/Audio/Plug-Ins/HAL-zoom-l8-backup
[ -d "$SRC" ] || { echo "build the driver first: make driver" >&2; exit 1; }
codesign --verify --strict "$SRC"
if [ -d "$DST" ]; then
	# keep the previous version for rollback (outside the HAL folder, so it is not loaded)
	mkdir -p "$BACKUP_DIR"
	rm -rf "$BACKUP_DIR/ZoomL8.driver"
	cp -R "$DST" "$BACKUP_DIR/ZoomL8.driver"
fi
rm -rf "$DST.new"
cp -R "$SRC" "$DST.new"
chown -R root:wheel "$DST.new"
chmod -R go-w "$DST.new"
rm -rf "$DST"
mv "$DST.new" "$DST"
# launchctl kickstart is refused while SIP is on; launchd restarts coreaudiod after a kill
killall coreaudiod
echo "installed $(defaults read "$DST/Contents/Info" CFBundleShortVersionString) to $DST"
