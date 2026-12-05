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
| Unit (simulated) | `make test`: clock (DLL) and ring with deterministic jitter models, under ASan/UBSan and TSan | Clock tracking ±100 ppm, stall and burst handling, gap/resume continuity, lock-free ring correctness |
| Driver on hardware, test host | `tests/stress.sh`: `tests/halhost.m` loads the real `ZoomL8.driver` binary and calls it the way coreaudiod does, against the real L-8 | Driver logic, USB engine, recovery, concurrency. **Not** coreaudiod's sandbox or real HAL scheduling |
| Installed in coreaudiod with OBS | `tests/obs/cycles.mjs` (restart cycles), QuickTime tests, 3-hour recording | The release criterion |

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

On 5813ac6, across all 100 recordings (99 passed): 0 missing frames, 0 clock resyncs, 0 USB losses, 0 HAL input-time skips or repeats, smallest data margin 889 frames (18.5 ms) beyond any read, no manual intervention. First audio 0.89–1.07 s after launch; OBS exits 144–173 ms after quit.

The one failure on 5813ac6 is a 10 ms block of exact zeros followed by a ≈1536-sample offset, 2.7 s into a recording. Every read HAL made from the driver for that recording was contiguous and complete, and neither coreaudiod nor OBS logged an overload, so the zeros were inserted downstream of the driver (most likely OBS's Core Audio client re-aligning after its IO thread ran late). Not reproduced in 40 further cycles with Splitwave or Spotify open.

### Pending

- QuickTime recording while OBS restarts, in both launch orders. Blocked: QuickTime on the test Mac cannot record from any microphone (the built-in one fails too), probably missing microphone permission. On macOS 26 QuickTime's scripting cannot select a recording device or preset, so the test makes our device the default input for its duration.
- 3-hour OBS recording with drift measurement. (Driver level, test host: tone frequency error 0.000 ppm against the L-8 clock over 3 h; the L-8 runs at +0.05 ppm against the Mac host clock, measured directly over 60 s.)
- Physical unplug/replug (needs someone at the mixer).
