# Build, install, uninstall, rollback

The driver is an AudioServerPlugIn: a bundle in `/Library/Audio/Plug-Ins/HAL` that Core Audio loads
into its sandboxed driver host. It publishes two inputs and two outputs:

| | Master | Multitrack | USB 1-2 | USB 3-4 |
|---|---|---|---|---|
| Name | `Zoom L-8 Master (zoom-l8-macos)` | `Zoom L-8 Multitrack (zoom-l8-macos)` | `Zoom L-8 USB 1-2 (Ch 7)` | `Zoom L-8 USB 3-4 (Ch 8)` |
| UID (what apps save) | `nl.jeroenrinzema.zoom-l8.master` | `nl.jeroenrinzema.zoom-l8.multitrack` | `nl.jeroenrinzema.zoom-l8.usb12` | `nl.jeroenrinzema.zoom-l8.usb34` |
| Direction | input | input | output | output |
| Channels | 1 = Master L, 2 = Master R | 1–2 Master L/R, 3–8 Ch 1–6, 9–10 Ch 7 L/R, 11–12 Ch 8 L/R | 1 = USB 1, 2 = USB 2 (mixer Ch 7) | 1 = USB 3, 2 = USB 4 (mixer Ch 8) |
| Can be the default device | yes (input) | no | yes (output, never for alert sounds) | yes (output, never for alert sounds) |
| Format | 48 kHz, Float32 | 48 kHz, Float32 | 48 kHz, Float32 | 48 kHz, Float32 |

The devices exist for as long as the driver is loaded, whether or not the L-8 is connected.
Without the L-8 the inputs deliver silence, so a saved OBS source never loses its device.

## Requirements

- macOS 13 or later, Apple Silicon or Intel (universal binary).
- Xcode command line tools (`clang`, `codesign`).
- The L-8 set to 48 kHz (System → Sample Rate). At any other rate the driver refuses to stream
  and delivers silence rather than wrong-speed audio.

## Build

```sh
make tools driver        # build/ZoomL8.driver plus the CLI tools
make test                # unit tests (ASan/UBSan) and the verifier self-test
```

## Installer package

```sh
make pkg                                   # build/zoom-l8-macos-<version>.pkg (unsigned)
make pkg PKG_SIGN_ID="Developer ID Installer: …"   # signed, for distribution (then notarize)
```

The package installs the driver and restarts coreaudiod. Uninstall stays `scripts/uninstall.sh`.

## Install / update (administrator)

```sh
sudo scripts/install.sh
build/l8ctl wait-streaming   # exits 0 once the driver streams from the L-8
```

Run it from a location outside `~/Documents`, `~/Desktop` and `~/Downloads`. macOS privacy protection
stops administrator shells (such as `osascript … with administrator privileges`) from reading those
folders. Copying `build/ZoomL8.driver` and `scripts/` to `/Users/Shared/…` first works.

`install.sh` copies the bundle, keeps the previously installed version in
`/Library/Audio/Plug-Ins/HAL-zoom-l8-backup` for rollback, and restarts `coreaudiod` with `killall` (launchd restarts it; `launchctl kickstart` is refused
while System Integrity Protection is on). The restart
interrupts all audio on the Mac for about a second; don't run it during an event.

## Uninstall (administrator)

```sh
sudo scripts/uninstall.sh
build/l8ctl handback          # no admin needed: re-enumerates the L-8 so Zoom's driver can claim it
```

## Rollback to the previously installed version (administrator)

```sh
sudo scripts/rollback.sh
```

## Coexistence with Zoom's driver

Zoom's driver can stay installed; its files are never touched. Only one driver can stream from the
L-8 at a time.

- **Takeover is on by default:** if Zoom's driver holds the L-8 streaming interfaces when ours
  loads, ours re-enumerates the L-8 once and claims the interfaces as they reappear. That happens
  at most once per 10 s. Zoom's "ZOOM L-8 Driver" device then delivers no audio.
- **The device guard:** Zoom's driver resets the whole L-8 whenever OBS (or zoom.us) starts or quits
  (see [investigation.md](investigation.md)). While our driver streams, it keeps the L-8 device open,
  which makes those resets fail harmlessly. If a reset does get through (for example in the short
  moment after the L-8 is plugged in), the driver recovers by itself after about 100 ms of silence.
- **Still, don't use Zoom's L-8 device in OBS while this driver is installed.** Point sources at
  "Zoom L-8 Master (zoom-l8-macos)". (OBS mixes a multichannel input down to stereo, so the Multitrack
  device is for apps that record channels separately, such as a DAW.)
- `build/l8ctl takeover off` disables takeover (persisted by Core Audio). Our driver then only
  streams when the interfaces are free.

### Removing Zoom's driver (optional)

Zoom's driver (package `jp.co.zoom.L-8Audio.installer`, version 1.1.2) installs a single bundle,
`/Library/Audio/Plug-Ins/HAL/ZOOM L-8 USB Audio.driver`. Removing it takes "ZOOM L-8 Driver" out of
every device list, ends its resets, and lets our driver open the L-8 without a takeover. The zoom.us
video app is a different product and is not affected. To remove it while keeping a copy:

```sh
sudo mkdir -p /Users/Shared/zoom-l8-backup
sudo mv "/Library/Audio/Plug-Ins/HAL/ZOOM L-8 USB Audio.driver" /Users/Shared/zoom-l8-backup/
sudo pkgutil --forget jp.co.zoom.L-8Audio.installer
sudo killall coreaudiod
```

To restore it, move the bundle back to `/Library/Audio/Plug-Ins/HAL/` and run `sudo killall coreaudiod`
(or reinstall Zoom's package). Our `uninstall.sh` and `rollback.sh` do not bring Zoom's driver back.

## Diagnostics

```sh
build/l8ctl status            # USB state, sessions/losses/takeovers, clock, IO counters
build/l8ctl tone 60           # 997 Hz on USB return 1 and 1499 Hz on USB return 2 for 60 s (max 6 h, 0 = off)
build/l8loop -d 10            # plays tones into both outputs and records them back (level, continuity, latency)
log stream --predicate 'subsystem == "nl.jeroenrinzema.zoom-l8"'
```

The tone is a diagnostic. It is audible on the L-8 Master whenever the USB channel is up, it replaces
whatever plays on the USB 1-2 output, and it switches itself off after the requested time.

## Signing and entitlements

| Use | Signing | Entitlements | Status |
|---|---|---|---|
| Local build on your own Mac | ad hoc (`codesign -s -`, the default `SIGN_ID`) | none | Builds and loads in the test host; **loading by coreaudiod is not yet verified** (install pending) |
| Local build, development identity | `make driver SIGN_ID="Apple Development: …"` | none | Not yet tested |
| Distribution to other Macs | Developer ID Application, hardened runtime, secure timestamp, notarized `.pkg` | none | Not done yet |

- **No Apple-granted entitlements are needed.** That is the main reason this project uses an
  AudioServerPlugIn rather than a DriverKit extension: DriverKit needs USB-transport and
  audio-family entitlements that Apple must grant for distribution.
- **Sandbox access to USB:** the driver host is sandboxed. The plug-in declares the IOKit user
  clients it opens in `Info.plist` under `AudioServerPlugIn_IOKitUserClients`:
  - `AppleUSBHostFrameworkInterfaceClient` and `AppleUSBHostFrameworkDeviceClient` (IOUSBHost.framework; the names were observed in the I/O Registry on this Mac);
  - plus the IOUSBLib class names Zoom's plug-in uses.
- **Signing identities on the development Mac:**
  - "Apple Development: Jeroen Rinzema" (team 97JW6XK5WV, CloudProud B.V.)
  - "Developer ID Application: CloudProud B.V."

  Which identity signs public releases is still open.
