# zoom-l8-macos

Open-source macOS driver work for the Zoom LiveTrak L-8 (USB `1686:0525`). The goal is reliable stereo
(Master L/R) capture at 48 kHz in OBS on Apple Silicon.

Status:
- Direct USB capture: verified on hardware.
- Core Audio driver: verified in a test host that loads the real driver binary against the L-8.
- Installation into coreaudiod and OBS restart testing: pending.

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
