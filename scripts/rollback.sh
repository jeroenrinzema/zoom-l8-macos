#!/bin/bash
# Restore the driver version that was installed before the last install.sh. Needs administrator rights.
set -euo pipefail
DST=/Library/Audio/Plug-Ins/HAL/ZoomL8.driver
BACKUP=/Library/Audio/Plug-Ins/HAL-zoom-l8-backup/ZoomL8.driver
[ -d "$BACKUP" ] || { echo "no backup at $BACKUP" >&2; exit 1; }
rm -rf "$DST"
cp -R "$BACKUP" "$DST"
chown -R root:wheel "$DST"
# launchctl kickstart is refused while SIP is on; launchd restarts coreaudiod after a kill
killall coreaudiod
echo "rolled back to $(defaults read "$DST/Contents/Info" CFBundleShortVersionString)"
