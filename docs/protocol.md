# Zoom LiveTrak L-8 USB protocol

Verified on an L-8 (USB `1686:0525`, bcdDevice 0x0006, high speed) at 48 kHz on macOS 26.7.3.
Source of the initial hypothesis: [sreimers/zoom-l8](https://github.com/sreimers/zoom-l8) (Linux ALSA driver, GPL-2.0-or-later).
No code from that project is used here; only the protocol facts below, each re-verified on hardware.

## Descriptors (from `build/l8probe`)

The device is UAC2 wrapped in vendor class 255, so Apple's USB audio class driver never binds to it.

| Interface | Alt | Endpoint | Meaning |
|---|---|---|---|
| 0 | 0 | none | Audio control (UAC2 CS descriptors: clock source 0x28, terminals 0x02/0x14/0x03/0x15) |
| 1 | 0 | none | Playback idle |
| 1 | 1/2/3 | 0x01 bulk OUT, 512 B | Playback, 32 channels, 4-byte subslots, 16/24/32-bit resolution |
| 2 | 0 | none | Capture idle |
| 2 | 1/2/3 | 0x82 bulk IN, 512 B | Capture, 32 channels, 4-byte subslots, 16/24/32-bit resolution |

Clock source 0x28 is an internal programmable clock (`bmAttributes` 0x03); frequency control is read/write.

## Streaming

- Select alt 3 (32-bit) on interfaces 1 and 2. Bulk transfers carry frames of **32 slots × 4 bytes, S32LE** (128 bytes); a 512-byte packet holds 4 frames.
- Capture slots: 0 Master L, 1 Master R, 2..11 the per-channel recording signals, 12..31 unused. The driver's Multitrack device exposes slots 0..11 in this order as channels 1..12: slots 2..7 = Ch 1..Ch 6 (mono), 8/9 = Ch 7 L/R, 10/11 = Ch 8 L/R (stereo channels).
  - Verified through the driver's Multitrack device: a signal on mixer input *n* (1..6) appears only on slot *n*+1 (Multitrack channel *n*+2); the other channel slots stay at their noise floor (about −90 dBFS).
  - Verified: slots 8, 9, 10, 11 carry USB returns 1, 2, 3, 4 bit-exactly (−20.00 dBFS in, −20.00 dBFS out, crosstalk below −200 dB) in this unit's current mixer configuration.
  - Verified with all faders at 0 dB: a 997 Hz tone on USB 1 arrives on slot 0 (Master L) and a 1499 Hz tone on USB 2 on slot 1 (Master R), each at −20.25 dBFS (sent at −20.00), with no detectable leakage into the other side (below the verifier's −47 dB floor). The mixer meters showed the tones too (confirmed by the user).
- Playback slots: 0..3 = USB 1..4. The driver's output "USB 1-2 (Ch 7)" fills slots 0/1 and "USB 3-4 (Ch 8)" slots 2/3; slots 4..31 stay zero.
- Loopback: capture slots 8..11 carry USB returns 1..4 bit-exactly (above), so the Multitrack device's channels 9..12 are a digital loopback of the two outputs. `tools/l8loop.m` uses that to test the outputs.
- Samples use all 32 bits (low bytes are non-zero), not 24-bit-in-32.
- The engine keeps an OUT stream running while capturing (zeros when there is nothing to play), as the upstream driver does. Whether IN streams without OUT, or keeps streaming when OUT runs dry, has not been tested.
- OUT queue depth: 512 transfers of 64 frames (683 ms) while no output device plays, 16 (21 ms) while one does. The L-8 consumes OUT data at its own clock, the same clock as IN.

## Sample rate

`GET CUR` on the clock source: `bmRequestType 0xA1, bRequest 0x01, wValue 0x0100, wIndex 0x2800, wLength 4` returns a little-endian `uint32` rate. Verified to return 48000 while the mixer is set to 48 kHz.

## Measured (direct capture, `l8rec`)

- 30 s Master capture: 1,440,000 frames, 0 IN errors and 0 OUT errors, first audio 4.9 ms after start; `l8verify` on Master L/R: PASS (no dropouts, discontinuities or phase steps).
- `l8verify` on the USB-return loop tones: no discontinuities, no phase steps, 0.000 ppm (tone source and capture share the L-8 clock).
- Host-clock rate over 10 s: 47,995 Hz. This includes start-up jitter; long-run drift is measured in the 3-hour test.
