# Investigation: L-8 dropouts with Zoom driver 1.1.2 and OBS

Machine: MacBook Pro M3 Max, macOS 26.7.3 (25G342), OBS 33.0.3, Zoom L-8 driver 1.1.2.
Evidence comes from kernel and Core Audio logs and from disassembly of the installed Zoom plugin.
Observations are kept apart from conclusions.

## Observation 1: the L-8 re-enumerates about once per second while OBS runs

- Kernel: `AppleUSBHostPort::terminateDevice: destroying 0x1686/0525/0006 (L-8): reset API call`, then re-enumeration, about 60 times a minute.
- Between 18:00 and 23:35 on 2026-12-04, resets happened only while an OBS process was running.
  - OBS quit at 19:33:48.5; the last reset was at 19:33:48.8.
  - OBS quit at 23:42:06.7; the last reset was at 23:42:06.5. From then on the device's registry ID stayed constant.
  - ChatGPT (also a USB client, see below) ran through 19:34–23:19 without any resets.
- The loop also occurred in OBS Safe Mode (OBS log 19:19, `Safe Mode enabled`).
- OBS shows the effect as `coreaudio: device 'ZOOM L-8 Driver' disconnected or changed` followed by `failed to get name: 560947818` ('!obj') every 2 s.

## Cause found in the Zoom plugin (`ZOOM L-8 USB Audio.driver`, arm64 slice, symbols present)

- `ItfAudioPlugin_USB::ReEnumerate()` calls `IOUSBDeviceInterface::USBDeviceReEnumerate` (vtable +0x128). Its only callers:
  - `ItfAudioPlugin_Device::AddDeviceClient`: if the client's bundle ID passes `Customize::IsInterleaved` and it is the first such client, it sets "interleaved" mode and **re-enumerates the device**.
  - `ItfAudioPlugin_Device::RemoveDeviceClient`: when the last such client leaves, it clears the mode and **re-enumerates again**.
- `Customize::IsInterleaved` is a `CFStringHasPrefix` test against two strings. The only bundle-ID strings in the binary are `com.obsproject.obs-studio` and `us.zoom.xos`.
- Conclusion: OBS opening the Zoom device makes the driver reset the L-8. The reset removes the device, which removes OBS as a client and triggers another reset. OBS then reconnects and the cycle repeats. That matches the timing above.

### It also fires when OBS merely starts or quits

During a 1-hour soak of our driver, with OBS's test collection *not* using Zoom's device at all, the
L-8 was reset twice: when OBS was launched (01:02:31) and when it was terminated (01:06:58). Core Audio
registers every process that looks at a device as a client of that device, so Zoom's
`AddDeviceClient`/`RemoveDeviceClient` run for OBS anyway.

`ItfAudioPlugin_USB::ReEnumerate()` is: `USBDeviceOpen` (non-seizing, vtable +0x40); if that fails,
return; otherwise `USBDeviceReEnumerate(0)` (+0x128) and `USBDeviceClose` (+0x48). Our driver therefore
keeps the L-8 *device* open while it streams (the "device guard"). Zoom's reset attempts then fail
harmlessly. Verified by replaying exactly that call sequence 5 times during a recording: all refused,
0 gaps.

## Observation 2: Zoom helper crashes

- `com.apple.audio.Core-Audio-Driver-Service.helper` (the process hosting Zoom's plugin): 15 reports on 2026-12-03 and 1 on 2026-12-04 23:38:52.
- All are `EXC_BAD_ACCESS` at `0x160` in `ItfAudioPlugin_USB::GetPhysicalFormatForOutput`, called from a stream `GetPropertyData`.
- The 23:38:52 crash came right after a reset at 23:38:52.187. A null object dereferenced while the device is torn down by a re-enumeration fits, but this is **not proven**: the 12-03 logs had already rotated, and some dropouts produced no crash report.

## Observation 3: other processes seize the whole device

- Chromium/CEF's bundled libusb (thread `org.libusb.device-hotplug`) in OBS (obs-browser), Spotify and ChatGPT opens the **device** with `USBDeviceOpenSeize` on every arrival to read descriptors.
- Kernel log: `AppleUSBHostUserClient::openGated: failed to open L-8: provider is already opened for exclusive access by pid …`.
- This explains the noise around each re-enumeration. No reset was attributed to it.
- Design consequence: our driver opens **interfaces only**, never the device, and never resets the device.

## Coexistence with the installed Zoom driver

- Zoom's helper keeps streaming interfaces 1 and 2 open exclusively at all times, even when idle; interface 0 is free.
- Neither `USBInterfaceOpenSeize` (IOUSBLib) nor `IOUSBHostObjectInitOptionsDeviceSeize` (IOUSBHost) can take them: `kIOReturnExclusiveAccess`, because the owner does not agree to close.
- After a re-enumeration, Zoom's helper opens the interfaces about 530 ms after the device arrives. `l8rec --takeover` re-enumerates and claims them within 5–6 ms. When it re-enumerates again at the end, Zoom's helper reacquires them; this was verified with `l8probe --try-open`.
