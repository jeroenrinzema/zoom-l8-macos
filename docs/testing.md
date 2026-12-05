# Testing

All hardware tests use one L-8 (USB `1686:0525`, firmware bcdDevice 0x0006) on a MacBook Pro M3 Max,
macOS 26.7.3, with all mixer faders at 0 dB.

**Known test signal:** the driver can play 997 Hz on USB return 1 and 1499 Hz on USB return 2 (−20 dBFS).
The L-8 mixes these into Master L and Master R, so every recording carries a tone on each side that came
through the mixer hardware. `build/l8verify` fits both tones every 10 ms and fails on:
- silence or dropouts;
- discontinuities, i.e. sample-level residual spikes, which catches single dropped or duplicated frames;
- phase steps;
- a missing tone (wrong source, such as a fallback microphone);
- swapped channels.

`tests/verify_selftest.py` proves it does: 11 synthetic cases.

## Test levels

| Level | What runs | What it proves |
|---|---|---|
| Unit (simulated) | `make test`: clock (DLL), capture ring and playback path with deterministic jitter models, under ASan/UBSan and TSan | Clock tracking ±100 ppm, stall and burst handling, gap/resume continuity, lock-free ring correctness; playback ring never replays old audio and goes silent at once on stop; OUT queue depth changes without gaps, fill position recovers from underruns and clock steps |
| Driver on hardware, test host | `tests/stress.sh`: `tests/halhost.m` loads the real `ZoomL8.driver` binary and calls it the way coreaudiod does, against the real L-8 | Driver logic, USB engine, recovery, concurrency. **Not** coreaudiod's sandbox or real HAL scheduling |
| Installed in coreaudiod with OBS | `tests/obs/cycles.mjs` (restart cycles), QuickTime tests, 3-hour recording | The release criterion |
| Installed, output devices | `build/l8loop`: plays tones into the outputs and records them back through the L-8's USB returns (Multitrack channels 9–12) | Output level, continuity, channel order (with `l8verify`) and latency |

## Results so far

### Direct USB capture (`l8rec`), hardware

| Test | Result |
|---|---|
| 10 s and 30 s Master capture | PASS. Master L carries the USB 1 tone and Master R the USB 2 tone (verified order); 0 USB errors; first audio 4.9 ms |
| 60 s completion timing | Jitter p1/p50/p99 = −220/−30/+300 µs, one 12 ms stall; L-8 clock +0.05 ppm against the host clock |

### Driver in the test host, hardware (build 2689d29 and later)

| Test | Result |
|---|---|
| Property queries | 106.7 M calls from 8 threads, including too-small buffers and invalid objects/selectors: 0 unexpected results, no crash |
| 20 s recording | PASS: 0 missing frames, 0 backwards zero timestamps |
| 60 s, 4 IO clients + 8 property-storm threads (1.30 B calls) + 300 start/stop cycles + 294 whole-device seizes by another process | PASS: 0 gaps, 0 discontinuities, 0 USB errors |
| 3 forced USB losses (real re-enumerations) in 30 s | PASS with 3 expected gaps of 100–110 ms each; reclaimed 39–47 ms after each loss; no other discontinuity |
| 3 injected stream faults (device stays present) | PASS with 3 expected gaps of 240–250 ms each |
| 1-hour soak (3 IO clients, 98.5 B property calls, 17,691 device seizes) | 0 driver-caused gaps; 337,500 IO cycles with no backwards timestamp; clock stable (12 stalls skipped, 0 resyncs). It recorded 2 gaps of 80–90 ms: Zoom's driver resetting the L-8 when OBS was launched and killed (see investigation.md), each recovered automatically. That led to the device guard |
| Device guard: 5 replays of Zoom's reset call sequence plus seize attacks, 30 s | PASS: all resets refused, 0 of 147 seizes succeeded, 0 gaps |
| `tests/stress.sh quick` on the guard build | 8/8 PASS |
| 3-hour soak on the guard build (60df695): 3 IO clients, 281 B property calls, 53,079 seize attempts, 6 Zoom-style resets | **PASS**: 10,800.000 s (518,400,000 frames), 0 gaps, 0 discontinuities, 0 phase steps, 0 missing frames, 1 USB session (0 losses, 0 USB errors), 1.01 M IO cycles with no backwards zero timestamp, 0 clock resyncs; all Zoom-style resets and seizes refused; 4.15 GB output (RF64 path exercised) |

### Bugs found by these tests and fixed

- **Clock-recovery lockout.** Early completions after a stream restart wound the rate estimate up to +694 ppm. With the clock then ahead of the data, every later completion looked like a stall and was skipped, so the loop could never re-lock. First fixed with asymmetric outlier rules; those were later replaced by the windowed-minimum loop (below).
- **Slow recovery after a stream fault without disconnect.** Recovery waited for a new device object, about 3 s. Fixed: the same device is retried after 20 ms.
- **OBS start/quit reset the L-8 via Zoom's driver** (found by the soak). Fixed: our driver keeps the device open while streaming.
- **Wrong OwnedObjects answers.** The class-ID qualifier was ignored. Fixed, and covered by the property test.
- **Stale loss events.** A loss event from an old USB session could tear down a new one. Fixed: each session gets its own generation number.
- **Clock stuck in "early" mode inside coreaudiod** (found by the OBS cycles, build 323c67d). In the Core Audio driver helper, USB completions are handled in batches; the asymmetric outlier rules then kept the loop in its early state for ~30 min with a frozen rate, and recordings that started while Spotify launched had misaligned reads in their first seconds. Reproduced in a unit test (batched completions with 50–300 ms stalls: old loop pinned at −300 ppm, 150–190 ms behind the data). Fixed in fd27d9e: the loop is fed the earliest completion of each 100 ms window; batched simulation: rate within 1.4 ppm, at most 2 frames behind the data.
- **Audio lost while the driver helper is throttled** (found by the OBS cycles, build fd27d9e). While no app does IO, macOS caps the helper's priority, and app launches/quits then delay our USB completions by up to 449 ms (50 of 51 logged stalls began with IO stopped). The 43 ms transfer queue ran dry, L-8 audio was lost, and recordings starting right after had gaps and a clock resync. Fixed in 5813ac6: 683 ms of transfers stay queued at the USB controller, which keeps filling them by DMA during a stall.
- **False HAL-skip alarms with several apps on one device** (found while a second app read Master next to OBS, build 91b78c0). HAL reads a device's input as one sequence and splits it between clients ([S, S+344) for one, [S+344, S+512) for the other), so tracking continuity per client reported a jump on every cycle (189 in one second) although OBS's recording was clean. Fixed in e307c69: continuity is tracked per device.

### Installed driver (coreaudiod), hardware, OBS 33.0.3, macOS 26

Every cycle: launch OBS with the saved L8Test profile/collection (source = our device), record 30 s, quit, then verify the recording's audio against the driver's diagnostic tones (997 Hz left, 1499 Hz right, routed USB 1/2 → Master) and check the driver's counters for the recording. That the audio came from our driver is shown by the tones (present only on our device's stream, at the expected −19.75 dBFS) and by the driver's frames-read counter covering the recording.

| Build | Variant | Passed | Failures |
|---|---|---|---|
| 323c67d | Apps closed | 20/20 | — |
| 323c67d | Spotify + Splitwave open | 20/20 | — |
| 323c67d | Spotify launched and quit with OBS | 17/20 | 1 runner bug; 2 misaligned reads at recording start (clock lockout, above) |
| fd27d9e | Apps closed | 20/20 | — |
| fd27d9e | Spotify + Splitwave open | 19/20 | one 16-sample skip |
| fd27d9e | Spotify launched and quit with OBS | 15/20 | 3 misaligned starts, 2 helper stalls (one lost 0.6 s) |
| **5813ac6** | Spotify launched and quit with OBS | **20/20** | — |
| **5813ac6** | Apps closed | **20/20** | — |
| **5813ac6** | Spotify + Splitwave open | **19/20** | one 10 ms block of zeros (below) |
| **5813ac6** | Splitwave open | **20/20** | — |
| **5813ac6** | Spotify open | **20/20** | — |
| **e307c69 (final)** | Spotify launched and quit with OBS | **20/20** | — |
| **e307c69 (final)** | Apps closed | **20/20** | — |
| **e307c69 (final)** | Spotify + Splitwave open | **20/20** | — |
| **e307c69 (final)** | Splitwave open | **20/20** | — |
| **e307c69 (final)** | Spotify open | **20/20** | — |

On the final build e307c69 (Master + Multitrack devices), across all 100 recordings: 100 passed, 0 missing frames, 0 clock resyncs, 0 USB losses, 0 HAL input-time skips or repeats, smallest data margin 997 frames (21 ms) beyond any read, no manual intervention. First audio 0.89–1.06 s after launch; OBS exits 145–183 ms after quit; audio track 64–155 ms shorter than the video track (OBS starting its audio after the video).

On 5813ac6 the same 100 cycles gave 99 passes. The one failure is a 10 ms block of exact zeros followed by a ≈1536-sample offset, 2.7 s into a recording with Spotify and Splitwave open. Every read HAL made from the driver for that recording was contiguous and complete, and neither coreaudiod nor OBS logged an overload, so the zeros were inserted downstream of the driver (most likely OBS's Core Audio client re-aligning after its IO thread ran late). Not reproduced in the 142 OBS cycles after it.

Other hardware tests on the installed driver:

| Test | Build | Result |
|---|---|---|
| **3-hour OBS recording** (one OBS recording of 10,800 s) | e307c69 | **PASS**: 10,799.872 s of audio, 0 gaps, 0 discontinuities, tone frequency error 0.000 ppm, 0 missing frames, 0 HAL skips/repeats, 0 clock resyncs, 0 USB losses, smallest margin 844 frames (18 ms). Drift: the audio track is 131 ms shorter than the recording's wall-clock time and 161 ms shorter than the video track; 30 s recordings show 135–199 ms and 64–155 ms (OBS's start offset), so drift over 3 h is at most ~68 ms (≤ 6 ppm) and indistinguishable from zero. Driver clock sampled every 5 min: phase error ≤ 0.11 ms, rate estimate 47,999.3–48,000.3 Hz, no USB stalls during the recording |
| Long OBS recording (stopped after 1 h 29 m 36 s to install the next build) | 5813ac6 | 0 missing frames, 0 skips/resyncs, smallest margin 628 frames. Audio track 5376.277 s vs video 5376.333 s: the 56 ms difference is OBS's start offset (64–155 ms in 30 s recordings), so no audio/video drift over 90 min |
| Second apps reading during an OBS recording: Master, then Multitrack, then Master twice at once | e307c69 | PASS: OBS recording clean, 0 HAL skips/repeats, 0 missing frames |
| Multitrack channel order: a signal on each mixer input 1–6 in turn | 91b78c0 | Input *n* appeared only on Multitrack channel *n*+2; the other channel inputs stayed at their −90 dB noise floor. Master L/R and Ch 7 L/R carried the tone at the expected level; 0 HAL skips in 180 s |
| AVFoundation capture (QuickTime's API) from Master and Multitrack | 91b78c0 | Both recorded without error |
| Physical unplug/replug during an OBS recording, twice | 91b78c0 | The L-8 is USB-powered: unplugging switches it off and it reboots on replug. The driver delivered clean silence while it was gone and streamed again 89 ms after the L-8 reappeared (first test), without any action in OBS. After a cold boot the L-8 connects once, sends no audio for 3–4 s, disconnects itself and reconnects; the driver followed that reconnect within 65 ms and 61 ms. Zoom's driver and ChatGPT tried to open the L-8 on arrival and were refused. After the reboot the mixer passed no channel 7 signal to Master until its faders were moved |
| Physical unplug/replug during an OBS recording, **with batteries in the L-8** | e307c69 | **PASS** (verified with one expected gap): the mixer stayed on, enumerated once 3.6 s later, and the driver streamed again 53 ms after that; the recording has a single 3.7 s gap (cable out + 53 ms) and the tone at the reference −19.75 dBFS everywhere else, no other discontinuity, no fader action needed |
| QuickTime records while OBS is quit and relaunched 3 times (`quicktime.mjs qt-first`) | e307c69 | **PASS**: QuickTime's 72.2 s recording from Master has 0 gaps and 0 discontinuities; all 3 OBS cycles passed |
| OBS records while QuickTime starts, records 15 s, saves and quits, twice (`quicktime.mjs obs-first`) | e307c69 | **PASS**: OBS's 53.3 s recording 0 gaps; both QuickTime recordings clean |

QuickTime records from the device saved in its own preferences, not the system default input. On the test Mac that was Zoom's L-8 device, which is idle while our driver owns the L-8, so QuickTime first failed to record at all. The QuickTime test points that saved selection at our Master device for its duration and restores it afterwards. QuickTime files are verified with `l8verify --settle-ms 100`: its AAC encoder ramps in during the first tens of milliseconds of a take (seen as one residual spike 15 ms after the audio starts); later glitches still fail (covered by `tests/verify_selftest.py`).

Live-use notes from these tests: put batteries in the L-8 (or otherwise keep it powered) so a pulled cable does not reboot the mixer, and after any reboot move each fader once before going live. In QuickTime, choose "Zoom L-8 Master (zoom-l8-macos)" in the recording window's microphone menu.

### Playback build dc25e33 (Master + Multitrack inputs, USB 1-2 / USB 3-4 outputs), hardware

| Test | Result |
|---|---|
| Install | Default output and alert-sound device unchanged (MacBook speakers); the outputs can be the default output but never the alert device |
| Loopback, `build/l8loop` (tones into the outputs, recorded back through the L-8's bit-exact USB returns on Multitrack 9–12): USB 1-2 alone, USB 3-4 alone, both for 60 s | **PASS**: every tone returned at −20.00 dBFS (bit-exact), 0 gaps, 0 discontinuities, 0 playback underruns, 0 OUT re-syncs, 0 input misses. Output latency (app writes a sample until the L-8 returns it over USB) **51.6 ms**: the designed 43 ms plus ~9 ms inside the L-8 |
| 20 OBS cycles while playback on USB 3-4 started and stopped every 3 s (232 starts, each switching the OUT queue between 512 and 16 transfers) | **20/20**; 0 input misses, skips or resyncs, 0 playback underruns |
| OBS cycles, the five variants of the e307c69 round (Spotify launched with OBS, apps closed, Spotify + Splitwave open, each alone) | **100/100** |
| Across all 120 cycles of this round | 0 missing frames, 0 HAL skips/repeats, 0 clock resyncs, 0 USB losses |
| Spotify through Splitwave into USB 1-2 for 2 min | 5.8 M frames played, 0 underruns, no re-syncs; level on the channel 7 return followed the music |
| Long OBS recording with continuous playback on USB 3-4 throughout (stopped after 1 h 37 m 42 s at the user's request) | Tone continuous for 5,861.5 s: 0 discontinuities, 0 phase steps, frequency error 0.000 ppm, −19.75 dBFS; the last 0.9 s is the tone being switched off before the stop. Audio track 158 ms shorter than video (OBS start offset). Clock error ≤ 0.10 ms; 387 M frames played with 0 underruns and no re-syncs |
| One capture miss before this round (212 frames, 4.4 ms) | During an earlier run, at the moment Splitwave was launched via Spotlight and reconfigured: the system was heavily loaded and USB capture completions arrived ~37 ms late, beyond the 32 ms input safety offset. Not repeated in the 120 cycles and 97 minutes after it; if it recurs, raise the input safety offset to ~48 ms |
