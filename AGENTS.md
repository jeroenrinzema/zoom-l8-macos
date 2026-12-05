# AGENTS.md

macOS driver for the Zoom LiveTrak L-8 (USB `1686:0525`): an AudioServerPlugIn, `build/ZoomL8.driver`,
that `coreaudiod` loads from `/Library/Audio/Plug-Ins/HAL`. It publishes two inputs (48 kHz Float32):
`Zoom L-8 Master (zoom-l8-macos)` (UID `nl.jeroenrinzema.zoom-l8.master`, Master L/R; the default-capable
stereo device) and `Zoom L-8 Multitrack (zoom-l8-macos)` (UID `nl.jeroenrinzema.zoom-l8.multitrack`, 12
channels: Master L/R, Ch 1–6, Ch 7 L/R, Ch 8 L/R). Both read the same capture ring and clock. It also
publishes two stereo outputs on the same clock: `Zoom L-8 USB 1-2 (Ch 7)` (UID `nl.jeroenrinzema.zoom-l8.usb12`,
USB returns 1/2) and `Zoom L-8 USB 3-4 (Ch 8)` (UID `nl.jeroenrinzema.zoom-l8.usb34`, USB returns 3/4).
It exists because Zoom's driver 1.1.2 resets the L-8 whenever OBS starts, opens it or quits
([docs/investigation.md](docs/investigation.md)).

Commands here act on real hardware and on the audio daemon of the developer's own Mac. Sort every command
into one of the tiers below before running it.

## Safe: run freely

```sh
make tools driver        # build
make test                # unit tests + l8verify self-test; the check for any code change
build/l8probe            # interface ownership; never opens the device
build/l8ctl status       # installed driver state
build/l8verify file.wav --tone 0:997 --tone 1:1499
```

## Hardware tests without installing

`tests/stress.sh quick` loads the real driver binary in `tests/halhost.m` against the L-8. It needs the
L-8 connected at 48 kHz with the USB 1/2 channel and Master faders up, and the L-8 free: the installed
driver and any other `halhost` must not be streaming from it.

## Interrupts audio: ask the developer first

- `sudo scripts/install.sh`, `uninstall.sh`, `rollback.sh` restart `coreaudiod`: all audio on the Mac stops
  for about a second, so they wait until the developer is not streaming, recording or in a call.
  - Run them from outside `~/Documents`, `~/Desktop` and `~/Downloads` (copy `build/ZoomL8.driver` and
    `scripts/` to `/Users/Shared/…`); macOS privacy protection blocks admin shells from those folders.
  - After install, `build/l8ctl wait-streaming` exits 0 once the driver streams.
- `l8rec --takeover`, `l8ctl handback` and `l8ctl fault` re-enumerate the L-8 or break its stream.
- `l8ctl tone N` plays 997/1499 Hz on the L-8 Master and any monitors for N seconds.
- `l8loop` plays test tones into both outputs (mixer channels 7/8: audible on the Master and monitors).

## Design invariants

- Zoom's driver stays installed and its files stay untouched; the two drivers coexist.
- The driver opens USB interfaces. Its only device-level open is the device guard while streaming, which
  makes Zoom's resets fail. Device resets and seizing opens reproduce the bug this project fixes.
- At any L-8 sample rate other than 48 kHz the driver delivers silence on purpose.
- The outputs can never be the system (alert sound) device: alerts must never reach the live mix.

## Reporting results

Hardware results come from `l8verify` output: gaps, discontinuities, phase steps, channel order. Record
new ones in [docs/testing.md](docs/testing.md). Build, install and signing details live in
[docs/install.md](docs/install.md); the USB protocol in [docs/protocol.md](docs/protocol.md).
