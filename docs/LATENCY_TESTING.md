# Measuring latency

Network ping is **not** audio latency. Ping only covers the network; the audio path adds capture buffering,
packetisation, the jitter buffer and the phone's output path. V Monitor reports each part separately and
measures the real total acoustically.

## 1. True end-to-end latency (the number that matters)

The transmitter sends a short chirp at a known sample index. You cable the phone's earphone output back into
a second input of the **same** audio interface, so the outgoing chirp and the returning one are counted on
the same clock:

```
interface input 1 ──(unused or live source)
vmon-tx ── Wi-Fi ── phone ── 3.5 mm/USB-C out ──cable──> interface input 2
```

1. Cable: phone headphone output → interface input 2 (a 3.5 mm-to-jack cable; add a DI/pad if the input is
   mic-level). Set the phone's volume so the return peaks around −20 to −6 dBFS.
2. Run:
   ```
   vmon-tx --device "AudioBox" --channels 1 --channel 1 --measure --return-channel 2 --measure-count 200 --csv e2e.csv
   ```
3. Connect the phone in the app. A chirp goes out every 0.5 s. The console shows
   `END-TO-END (loopback)` with min/median/p95/p99/max. Each row is written to `e2e.csv`.

This measures the **whole** analog-to-analog path: ADC + capture buffer + packetisation + network + jitter
buffer + Android output + DAC. The analyser cross-correlates the chirp, so it works with inverted polarity
and noise (it accepts matches with normalised correlation ≥ 0.4). The longest latency it can detect is 0.45 s.

Repeat for each latency mode and each phone. Report median, p95 and p99, never a single best value.

## 2. With an external recorder (no second input)

Record two channels on any recorder: channel 1 from a split of the signal going into the PC, channel 2 from
the phone's earphone output. Generate a click track to play into the PC:
```
vmon-latency make-clicks clicks.wav --seconds 60 --interval 0.5
vmon-latency analyze recording.wav --ref 1 --ret 2 --csv out.csv
```

## 3. Breakdown shown live

| Part | Where to read it |
|---|---|
| Capture period | vmon-tx header (`period … ms`); the device's minimum applies |
| Packetisation | `--frames` / sample rate (64 → 1.33 ms) |
| Network one-way | app: `One-way p50/p95/p99` (clock-sync estimate); vmon-rx: transit |
| Network jitter | app: `jitter` (RFC 3550); `Timing … packet gap` = worst arrival gap per 2 s |
| Jitter buffer | app: `Jitter buf … avg, headroom` |
| Android output | app: `Output lat` (Oboe/AAudio estimate), `mmap`/`exclusive` |
| Underruns / loss / concealment / drift | app stats and the transmitter's per-receiver line |

`adb logcat -s VMonitor` prints a timing line every 2 s (packet gap, kernel-timestamped gap, callback gap,
buffer, headroom, underruns).

## 4. Receiver algorithm simulation

`windows\bin\vmon-playout-sim.exe` runs the Android jitter buffer and playout code on the PC against
simulated networks (jitter, loss, Wi-Fi stalls, outages, ±drift, 44.1 kHz output). Result on 2026-12-11
(buffer latency only, after 5 s):

| Scenario | p50 | p99 | underruns | drift est / true |
|---|---|---|---|---|
| Wired-like LAN, ultra-low | 2.92 ms | 3.87 ms | 1 | +51 / +50 ppm |
| Good 5 GHz Wi-Fi (12 ms stall every 10 s), balanced | 12.1 ms | 13.0 ms | 8 | −83 / −80 |
| same, stable | 16.9 ms | 17.1 ms | 1 | −83 / −80 |
| Busy Wi-Fi (35 ms stalls every 3 s, 1 % loss), stable | 40.2 ms | 41.8 ms | 4 | +117 / +120 |
| 1 % loss, redundancy 0 → 1 | concealed 29,825 → 585 frames | | | |

The simulation checks the algorithm. It does not replace measuring real phones on real Wi-Fi.

## 5. Phase 4 test plan

For each phone × mode × network: 10-minute run, record median/p95/p99 end-to-end, underruns per minute,
packet loss, drift. Then soak tests: 2 h continuous; walk to the far side of the stage; switch the AP
channel; unplug/replug earphones; kill and restart vmon-tx; turn the phone's screen off; enable Bluetooth.
