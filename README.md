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

This project replaces it with a small AudioServerPlugIn that publishes stable inputs, recovers
the USB clock itself, and keeps the L-8 open while streaming so Zoom's resets fail harmlessly. Zoom's
driver can stay installed. Full evidence: [docs/investigation.md](docs/investigation.md).

## Devices

The driver publishes two inputs and two outputs, all 48 kHz. They exist whenever the driver is loaded and
run on the same clock. While the L-8 is disconnected the inputs deliver silence.

| Device | UID | Channels |
|---|---|---|
| Zoom L-8 Master (zoom-l8-macos) | `nl.jeroenrinzema.zoom-l8.master` | 2 in: Master L/R |
| Zoom L-8 Multitrack (zoom-l8-macos) | `nl.jeroenrinzema.zoom-l8.multitrack` | 12 in: Master L/R and each mixer channel |
| Zoom L-8 USB 1-2 (Ch 7) | `nl.jeroenrinzema.zoom-l8.usb12` | 2 out: USB 1/2, mixer channel 7 |
| Zoom L-8 USB 3-4 (Ch 8) | `nl.jeroenrinzema.zoom-l8.usb34` | 2 out: USB 3/4, mixer channel 8 |

Multitrack channels:

| Channel | Signal |
|---|---|
| 1, 2 | Master L, Master R |
| 3–8 | Ch 1 – Ch 6 |
| 9, 10 | Ch 7 L, Ch 7 R |
| 11, 12 | Ch 8 L, Ch 8 R |

The L-8 sends these signals in slots 0–11 of each USB frame. All of them were verified on hardware through the
Multitrack device: Master L/R and Ch 7 L/R with a test tone, inputs 1–6 one at a time (each appeared only on
its own channel).

Master is the stereo device and the only one that can become the system's default input. In OBS, use
Master: OBS mixes all channels of a multichannel input down to stereo, so a Multitrack source would sum
every channel. Multitrack is meant for apps that record channels individually, such as a DAW.

## Playback

To play an app into the mixer, choose "Zoom L-8 USB 1-2 (Ch 7)" or "Zoom L-8 USB 3-4 (Ch 8)" as its output:
in Splitwave's router for Spotify, or as the speaker of a video-call app. Channel 7 plays USB 1-2 and
channel 8 USB 3-4 when the L-8 has USB set as their source. Both outputs can play at once.

- Alert sounds never go to the mixer: macOS can't pick these outputs for sound effects.
- There is no volume control on the Mac; use the channel's fader.
- Designed latency from an app to the mixer: 43 ms (a 32 ms safety offset, Core Audio's default
  512-frame buffer and 0.7 ms device latency), plus whatever the app buffers itself. `build/l8loop`
  measures it on the hardware, together with each output's level and continuity.
- The first ~0.7 s after an output starts is not heard. While nothing plays, the driver keeps 0.7 s of
  silence queued at the USB controller to ride out stalls of macOS's audio driver helper; that queue
  drains when an app starts playing.
- The diagnostic tone (`l8ctl tone`) replaces USB 1-2 while it is on.

## Working with AI coding agents

[AGENTS.md](AGENTS.md) tells coding agents (Codex, Claude Code, Cursor and others) how to build and test
this project, which commands interrupt audio or reset the L-8, and which design rules to keep.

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
build/l8loop -d 10 [--out usb12|usb34|both]          # outputs: loopback level, continuity and latency
make test                                            # unit tests + verifier self-test
```

`l8rec --takeover` is for machines where Zoom's driver holds the streaming interfaces. It re-enumerates
the L-8, claims the interfaces before Zoom's helper does, records, then re-enumerates again so Zoom's
driver gets the device back. Zoom's L-8 device is unavailable while this runs.

## License

MIT. Protocol knowledge was cross-checked against [sreimers/zoom-l8](https://github.com/sreimers/zoom-l8)
(GPL-2.0-or-later); no code from it is included.
