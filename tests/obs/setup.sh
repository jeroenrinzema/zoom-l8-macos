#!/bin/bash
# Create the isolated OBS test profile and scene collection "L8Test".
# Production profiles/collections are not modified. OBS remembers the last used
# profile/collection in user.ini [Basic]; tests/obs/restore.sh puts the previous
# selection back.
set -euo pipefail
OBS_DIR="$HOME/Library/Application Support/obs-studio"
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
# Outside ~/Documents: that folder is privacy-protected and would make OBS show a
# permission prompt (which blocks unattended runs).
REC_DIR="$HOME/Movies/zoom-l8-tests"
PROFILE_DIR="$OBS_DIR/basic/profiles/L8Test"
SCENE_FILE="$OBS_DIR/basic/scenes/L8Test.json"
UID_L8="nl.jeroenrinzema.zoom-l8.master"

if pgrep -x OBS >/dev/null; then
	echo "OBS is running; quit it first" >&2
	exit 1
fi
mkdir -p "$PROFILE_DIR" "$REC_DIR" "$REPO/recordings/obs-state"

# remember the user's current selection once (never overwritten by later runs)
STATE="$REPO/recordings/obs-state/previous-basic.ini"
if [ ! -f "$STATE" ]; then
	awk '/^\[Basic\]/{f=1} /^\[/{if($0!="[Basic]")f=0} f' "$OBS_DIR/user.ini" >"$STATE"
fi

cat >"$PROFILE_DIR/basic.ini" <<EOF
[General]
Name=L8Test

[Output]
Mode=Advanced
FilenameFormatting=l8test %CCYY-%MM-%DD %hh-%mm-%ss

[AdvOut]
RecType=Standard
RecFilePath=$REC_DIR
RecFormat2=mkv
RecEncoder=com.apple.videotoolbox.videoencoder.ave.avc
RecAudioEncoder=ffmpeg_pcm_s24le
RecTracks=1
RecSplitFile=false
RecRB=false

[Video]
BaseCX=640
BaseCY=360
OutputCX=640
OutputCY=360
FPSType=0
FPSCommon=30
ScaleType=bicubic
ColorFormat=NV12
ColorSpace=709
ColorRange=Partial

[Audio]
SampleRate=48000
ChannelSetup=Stereo
MonitoringDeviceId=default
MonitoringDeviceName=Default
EOF

# One scene with one Audio Input Capture bound to the driver's stable UID.
# No Desktop Audio / Mic/Aux global devices, monitoring off, track 1 only.
cat >"$SCENE_FILE" <<EOF
{
  "name": "L8Test",
  "current_scene": "L8",
  "current_program_scene": "L8",
  "scene_order": [{"name": "L8"}],
  "sources": [
    {
      "name": "L8", "uuid": "6b0c6f7e-1d1a-4c55-9a3e-2b1f0f8e0001",
      "id": "scene", "versioned_id": "scene",
      "settings": {"id_counter": 1, "custom_size": false, "items": [
        {"name": "L-8 Master", "source_uuid": "6b0c6f7e-1d1a-4c55-9a3e-2b1f0f8e0002",
         "visible": true, "locked": false, "id": 1}
      ]},
      "mixers": 0, "enabled": true, "muted": false, "volume": 1.0, "monitoring_type": 0
    },
    {
      "name": "L-8 Master", "uuid": "6b0c6f7e-1d1a-4c55-9a3e-2b1f0f8e0002",
      "id": "coreaudio_input_capture", "versioned_id": "coreaudio_input_capture",
      "settings": {"device_id": "$UID_L8"},
      "mixers": 1, "enabled": true, "muted": false, "volume": 1.0, "balance": 0.5,
      "sync": 0, "monitoring_type": 0
    }
  ],
  "groups": [],
  "transitions": [],
  "current_transition": "Fade",
  "transition_duration": 300,
  "quick_transitions": [],
  "saved_projectors": [],
  "modules": {}
}
EOF
echo "created profile $PROFILE_DIR and collection $SCENE_FILE (recordings -> $REC_DIR)"
