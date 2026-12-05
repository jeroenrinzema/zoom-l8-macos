# zoom-l8-macos

Open-source macOS driver work for the Zoom LiveTrak L-8 (USB `1686:0525`). The goal is reliable stereo
(Master L/R) capture at 48 kHz in OBS on Apple Silicon.

## Why this driver exists

Zoom's official L-8 driver (1.1.2) is unusable with OBS on macOS:

- **It resets the mixer whenever OBS starts, opens the device or quits.** The plug-in checks the bundle ID
  of every Core Audio client; for `com.obsproject.obs-studio` (and `us.zoom.xos`) it switches to an
  "interleaved" mode by re-enumerating the whole L-8 over USB. The reset removes the device, which removes
  OBS as a client, which triggers another reset. While OBS runs, the L-8 drops out about once per second.
- **Its Core Audio helper crashes** (`EXC_BAD_ACCESS` in `ItfAudioPlugin_USB::GetPhysicalFormatForOutput`),
  likely while the device is torn down by one of those resets.
- **It holds the L-8 streaming interfaces exclusively at all times**, even when idle, so no other software
  can capture from the mixer while it is installed.

This project replaces it with a small AudioServerPlugIn that publishes one stable stereo input, recovers
the USB clock itself, and keeps the L-8 open while streaming so Zoom's resets fail harmlessly. Zoom's
driver can stay installed. Full evidence: [docs/investigation.md](docs/investigation.md).

## Instructions for AI agents

Read this before building, installing or testing on the user's Mac. Commands touch real hardware and the
system audio daemon.

**Context**

- Product: `build/ZoomL8.driver`, an AudioServerPlugIn loaded by `coreaudiod` from
  `/Library/Audio/Plug-Ins/HAL`. It publishes `Zoom L-8 Master (zoom-l8-macos)`, UID
  `nl.jeroenrinzema.zoom-l8.master`, 2 channels (Master L/R), 48 kHz Float32.
- Sources: `src/` (driver and USB engine), `tools/` (CLIs), `tests/` (unit tests, HAL test host, stress
  and OBS suites), `scripts/` (install/uninstall/rollback). `build/` and `recordings/` are git-ignored.
- The L-8 must be set to 48 kHz. At any other rate the driver delivers silence by design.

**Build and check** (safe, no hardware or admin needed)

```sh
make tools driver   # universal binaries, -Werror; ad hoc signed by default
make test           # unit tests under ASan/UBSan + l8verify self-test
```

**Verify on hardware without installing**

```sh
build/l8probe                                     # who owns which interface; never opens the device
tests/stress.sh quick                             # loads the real driver binary in tests/halhost.m
build/l8verify file.wav --tone 0:997 --tone 1:1499
```

`tests/stress.sh` needs the L-8 connected at 48 kHz with the USB 1/2 channel and Master faders up,
and must not run while the installed driver or another `halhost` owns the L-8.

**Install / uninstall** (administrator; ask the user first)

```sh
sudo scripts/install.sh && build/l8ctl wait-streaming
sudo scripts/uninstall.sh && build/l8ctl handback
sudo scripts/rollback.sh
```

- Installing restarts `coreaudiod`: all audio on the Mac stops for about a second. Never do this while
  the user is streaming, recording or in a call.
- Run the scripts from outside `~/Documents`, `~/Desktop` and `~/Downloads` (copy `build/ZoomL8.driver`
  and `scripts/` to `/Users/Shared/…`): macOS privacy protection blocks admin shells from those folders.
- The scripts restart `coreaudiod` with `killall`; `launchctl kickstart` is refused under SIP.

**Diagnose the installed driver**

```sh
build/l8ctl status        # USB state, sessions/losses/takeovers, clock, IO counters
build/l8ctl tone 60       # 997 Hz on USB return 1, 1499 Hz on USB return 2, for 60 s
build/l8ctl takeover on|off
log stream --predicate 'subsystem == "nl.jeroenrinzema.zoom-l8"'
```

The tone is audible on the L-8 Master and in any monitors; tell the user before playing it.

**Rules**

- Never modify, move or delete Zoom's driver files. Coexistence is a design requirement.
- The driver opens USB interfaces, not the device, except for the device guard while streaming. Do not
  add device resets or seizing opens; they reproduce the bug this project exists to fix.
- `l8rec --takeover`, `l8ctl handback` and `l8ctl fault` re-enumerate the L-8 or break its stream and
  interrupt any audio through it. Ask before running them.
- Report test results from `l8verify` output (gaps, discontinuities, phase steps, channel order), not
  from "it played". Record new hardware results in [docs/testing.md](docs/testing.md).

## Status

- Direct USB capture: verified on hardware.
- Core Audio driver: verified in a test host that loads the real driver binary against the L-8
  (3-hour soak: 0 gaps, 0 discontinuities).
- Installation into coreaudiod and OBS restart testing: pending.

## Docs

- [docs/install.md](docs/install.md): build, install, uninstall, rollback, signing.
- [docs/investigation.md](docs/investigation.md): why the L-8 drops out with Zoom's driver 1.1.2 and OBS.
- [docs/protocol.md](docs/protocol.md): the USB protocol as verified on hardware.
- [docs/testing.md](docs/testing.md): test suites and results.

## Tools

```sh
make tools
build/l8probe [--try-open]     # descriptors and interface ownership (does not open the device)
build/l8rec -o out.wav -d 10 [--takeover] [--tone] [--all all12.wav]
build/l8verify file.wav --tone 0:997 --tone 1:1499   # continuity, dropout, drift and channel-order check
build/l8ctl status                                   # installed driver status / diagnostics
make test                                            # unit tests + verifier self-test
```

`l8rec --takeover` is for machines where Zoom's driver holds the streaming interfaces. It re-enumerates
the L-8, claims the interfaces before Zoom's helper does, records, then re-enumerates again so Zoom's
driver gets the device back. Zoom's L-8 device is unavailable while this runs.

## License

MIT. Protocol knowledge was cross-checked against [sreimers/zoom-l8](https://github.com/sreimers/zoom-l8)
(GPL-2.0-or-later); no code from it is included.
