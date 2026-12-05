#!/usr/bin/env python3
"""Self-test for build/l8verify: it must pass a clean two-tone recording and fail
every corrupted variant (dropped frame, duplicated frame, gap, silence, swapped
channels, missing tone). Uses only the standard library."""
import math
import os
import struct
import subprocess
import sys
import tempfile

RATE = 48000
L_HZ, R_HZ = 997.0, 1499.0
VERIFY = os.path.join(os.path.dirname(__file__), "..", "build", "l8verify")


def tone(n, start=0):
    out = []
    for i in range(start, start + n):
        out.append((int(0.1 * 2147483647 * math.sin(2 * math.pi * L_HZ * i / RATE)),
                    int(0.1 * 2147483647 * math.sin(2 * math.pi * R_HZ * i / RATE))))
    return out


def write_wav(path, frames):
    data = b"".join(struct.pack("<ii", l, r) for l, r in frames)
    fmt = struct.pack("<HHIIHH", 1, 2, RATE, RATE * 8, 8, 32)
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 4 + 8 + len(fmt) + 8 + len(data)) + b"WAVE")
        f.write(b"fmt " + struct.pack("<I", len(fmt)) + fmt)
        f.write(b"data" + struct.pack("<I", len(data)) + data)


def verify(path, extra=()):
    r = subprocess.run([VERIFY, path, "--tone", f"0:{L_HZ}", "--tone", f"1:{R_HZ}", *extra],
                       capture_output=True, text=True)
    return r.returncode, r.stdout


def main():
    base = tone(RATE * 4)
    cut = RATE * 2 + 123
    cases = {
        "clean": (base, 0),
        "dropped_frame": (base[:cut] + base[cut + 1:], 1),
        "duplicated_frame": (base[:cut] + [base[cut]] + base[cut:], 1),
        "zero_gap_10ms": (base[:cut] + [(0, 0)] * 480 + base[cut:], 1),
        "silence_1s": (base[:cut] + [(0, 0)] * RATE + base[cut + RATE:], 1),
        "swapped_channels": ([(r, l) for l, r in base], 1),
        "no_tone_noise": ([((i * 7919) % 2001 - 1000, (i * 104729) % 2001 - 1000) for i in range(RATE * 4)], 1),
    }
    gap = base[:cut] + [(0, 0)] * 4800 + base[cut + 4800:]  # 100 ms deliberate gap
    far = RATE * 3 + 77
    def click(frames, at):
        l, r = frames[at]
        return frames[:at] + [(min(l + 20000000, 2**31 - 1), r)] + frames[at + 1:]
    onset = [(0, 0)] * 1920 + click(tone(RATE * 2, 1920), 720)
    late_click = click(onset, RATE * 2)
    gap_cases = {
        "expected_gap": (gap, ["--expect-gaps", "1", "--max-gap-ms", "250"], 0),
        "gap_too_long": (gap, ["--expect-gaps", "1", "--max-gap-ms", "50"], 1),
        "unexpected_second_gap": (gap[:far] + [(0, 0)] * 960 + gap[far:], ["--expect-gaps", "1", "--max-gap-ms", "250"], 1),
        "gap_plus_dropped_frame": (gap[:far] + gap[far + 1:], ["--expect-gaps", "1", "--max-gap-ms", "250"], 1),
        # recorder start-up: 40 ms of silence, then the tone with a click 15 ms after its onset
        "onset_click_unsettled": (onset, [], 1),
        "onset_click_settled": (onset, ["--settle-ms", "100"], 0),
        # settling covers only the start: later glitches still fail
        "late_click_settled": (late_click, ["--settle-ms", "100"], 1),
        "late_dropped_frame_settled": (base[:cut] + base[cut + 1:], ["--settle-ms", "100"], 1),
    }
    failures = 0
    with tempfile.TemporaryDirectory() as d:
        for name, (frames, want) in cases.items():
            p = os.path.join(d, name + ".wav")
            write_wav(p, frames)
            rc, out = verify(p)
            ok = rc == want
            failures += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {name}: exit {rc} (want {want})")
            if not ok:
                print(out)
        for name, (frames, extra, want) in gap_cases.items():
            p = os.path.join(d, name + ".wav")
            write_wav(p, frames)
            rc, out = verify(p, extra)
            ok = rc == want
            failures += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {name}: exit {rc} (want {want})")
            if not ok:
                print(out)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
