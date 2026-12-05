#!/bin/bash
# Put back the profile/scene collection selection that was active before testing.
set -euo pipefail
OBS_DIR="$HOME/Library/Application Support/obs-studio"
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
STATE="$REPO/recordings/obs-state/previous-basic.ini"
[ -f "$STATE" ] || { echo "no saved selection at $STATE" >&2; exit 1; }
if pgrep -x OBS >/dev/null; then
	echo "OBS is running; quit it first" >&2
	exit 1
fi
python3 - "$OBS_DIR/user.ini" "$STATE" <<'EOF'
import sys
ini, saved = sys.argv[1], open(sys.argv[2]).read().strip().splitlines()
lines = open(ini).read().splitlines()
out, skip = [], False
for l in lines:
    if l.strip() == "[Basic]":
        out += saved
        skip = True
        continue
    if skip and l.startswith("["):
        skip = False
    if not skip:
        out.append(l)
open(ini, "w").write("\n".join(out) + "\n")
EOF
echo "restored:"; cat "$STATE"
