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

- **Clock-recovery lockout.** Early completions after a stream restart wound the rate estimate up to +694 ppm. With the clock then ahead of the data, every later completion looked like a stall and was skipped, so the loop could never re-lock. Fixed: early errors no longer touch the rate, and a persistent lateness triggers a phase resync. Covered by new unit tests.
- **Slow recovery after a stream fault without disconnect.** Recovery waited for a new device object, about 3 s. Fixed: the same device is retried after 20 ms.
- **OBS start/quit reset the L-8 via Zoom's driver** (found by the soak). Fixed: our driver keeps the device open while streaming.
- **Wrong OwnedObjects answers.** The class-ID qualifier was ignored. Fixed, and covered by the property test.
- **Stale loss events.** A loss event from an old USB session could tear down a new one. Fixed: each session gets its own generation number.

### Pending (needs installation into coreaudiod)

- 20 OBS quit/relaunch cycles with Spotify, QuickTime and Splitwave closed, and the same with Spotify and Splitwave running.
- QuickTime recording while OBS restarts, in both launch orders.
- 3-hour OBS recording with drift measurement. (Driver level: tone frequency error 0.000 ppm against the L-8 clock over 3 h; the L-8 runs at +0.05 ppm against the Mac host clock, measured directly over 60 s; the driver's clock estimate stayed within ±11 ppm with no resyncs.)
- Physical unplug/replug (needs someone at the mixer).
