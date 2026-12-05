#!/bin/bash
# Remove the zoom-l8-macos driver. Needs administrator rights.
# Afterwards run `build/l8ctl handback` (no admin needed) so Zoom's driver can claim the L-8 again
# without replugging.
set -euo pipefail
DST=/Library/Audio/Plug-Ins/HAL/ZoomL8.driver
rm -rf "$DST" "$DST.new"
# launchctl kickstart is refused while SIP is on; launchd restarts coreaudiod after a kill
killall coreaudiod
echo "removed $DST"
