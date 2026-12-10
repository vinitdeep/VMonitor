# V Monitor: low-latency wireless in-ear monitoring

A Windows PC captures a live input (mixer, interface or mic) and sends it as raw PCM over UDP on a
local network to Android phones, which play it on wired earphones. No cloud, no internet, no HTTP/TCP
for audio, no paid services.

```
 audio interface ──WASAPI exclusive──> vmon-tx.exe ──UDP 47800/47801──> V Monitor app ──AAudio (Oboe)──> earphones
                                       (Windows, C++)     local Wi-Fi     (Kotlin UI + C++ NDK engine)
```

Status as of 2026-12-11: **Phase 1 (Windows transmitter) and Phase 2 (Android receiver) work end to end**,
tested PC → phone with live input. **True acoustic end-to-end latency has not been measured yet**: that
needs the loopback cable described in [docs/LATENCY_TESTING.md](docs/LATENCY_TESTING.md). See
[Measured results](#measured-results) for what has and hasn't been verified.

## What is in the box

| Path | What |
|---|---|
| `windows/bin/vmon-tx.exe` | Transmitter: WASAPI exclusive capture → UDP. Live meters, per-receiver stats, loopback latency test. |
| `windows/bin/vmon-rx.exe` | PC test receiver: loss, reordering, RFC 3550 jitter, transit, drift; can record what it receives to WAV. |
| `windows/bin/vmon-latency.exe` | Offline latency analyser for 2-channel recordings + self-test. |
| `windows/bin/vmon-playout-sim.exe` | Runs the Android playout code (jitter buffer, drift, concealment) on the PC against simulated networks. |
| `android/app/build/outputs/apk/release/app-release.apk` | The Android receiver app (`com.vmonitor.app`). |
| `common/` | Wire protocol and lock-free helpers shared by both sides. |
| `docs/` | [PROTOCOL.md](docs/PROTOCOL.md), [LATENCY_TESTING.md](docs/LATENCY_TESTING.md), [DEPENDENCIES.md](docs/DEPENDENCIES.md). |

## Requirements

- **PC:** Windows 10/11 x64. Any WASAPI capture device; a USB/PCIe audio interface is best.
- **Phone:** Android 8.0+ (API 26). Wired earphones (3.5 mm or USB-C DAC). The app warns about Bluetooth and the speaker.
- **Network:** PC and phones on the **same** local network. A dedicated 5 GHz access point used only for
  monitoring, with the PC on Ethernet to that AP, is strongly recommended. Internet is not needed.

## Install

### Windows transmitter
The `.exe` files are self-contained (static MSVC runtime). Copy `windows\bin\vmon-tx.exe` anywhere and run it from a terminal.

The first time it runs, Windows Firewall may ask to allow `vmon-tx` on private networks. Allow it. Or add a rule
yourself from an **administrator** PowerShell:
```powershell
New-NetFirewallRule -DisplayName "V Monitor UDP" -Direction Inbound -Protocol UDP -LocalPort 47800 -Action Allow -Profile Private
```
If you use a VPN client (NordVPN etc.), enable its "allow LAN / local network" option, or disconnect it while monitoring.

### Android receiver
```powershell
adb install -r android\app\build\outputs\apk\release\app-release.apk
```
(or copy the APK to the phone and open it; allow "install unknown apps"). The release APK is signed with the
Android debug key. That's fine for sideloading but not for the Play Store.

## Run it

1. Find the PC's IP address on the monitor network: `ipconfig` (for example `192.168.1.20`).
2. List capture devices:
   ```
   vmon-tx --list
   ```
3. Start the transmitter on your interface (index or part of its name):
   ```
   vmon-tx --device "AudioBox" --channels 1 --channel 1 --buffer 64 --frames 64 --redundancy 1
   ```
   Stereo: `--channels 2 --channel 1` sends inputs 1+2. Test without an input: `--source tone`.
4. On the phone: open **V Monitor**, type the PC's IP, keep port `47800`, tap **Connect**. The status turns
   **Playing** and the transmitter console shows the receiver with its buffer, latency, loss and underruns.
5. Pick a latency mode: **Ultra-low** (smallest buffer, expect dropouts on a busy network), **Balanced**
   (default) or **Stable** (rides out Wi-Fi spikes).

If the phone can't reach the PC (firewall, client isolation on the AP), start the transmitter with the phone
as a static receiver: `--client <phone-ip>`. Audio then flows even if the phone's Hello packets are blocked.

## Transmitter options
```
--list                 list capture (and loopback) devices and exit
--device <n|text>      capture device: index from --list or part of its name (default: Windows default)
--loopback             capture what a playback device is playing (shared mode)
--shared               use shared mode instead of WASAPI exclusive
--exclusive-only       fail instead of falling back to shared mode
--channels 1|2         mono or stereo (default 1)
--channel <n>          first input channel to send, 1-based (default 1)
--buffer <frames>      requested device period: 32, 64, 128... (default 64; device minimum applies)
--frames <n>           frames per network packet (default 64 = 1.33 ms at 48 kHz)
--redundancy <0-3>     repeat the previous N blocks in every packet (default 1)
--port <n>             UDP port (default 47800)
--client <ip[:port]>   always send to this receiver (repeatable; port default 47801)
--source input|tone|click
--measure --return-channel <n> [--measure-count n] [--csv file]   loopback latency test
--no-device            no audio hardware: clock a test signal from the system timer
--duration <sec>  --name <text>  --no-qos  --plain
```

## Build from source

Windows (VS 2022 Build Tools with the C++ workload, Windows SDK, CMake ≥ 3.20):
```powershell
powershell -ExecutionPolicy Bypass -File windows\build.ps1     # → windows\bin\*.exe
windows\bin\vmon-latency.exe selftest                          # analyser accuracy check
windows\bin\vmon-playout-sim.exe                               # receiver algorithm simulation
```

Android (Android SDK with NDK 27.0.12077973 and CMake 3.22.1, JDK 17+; Android Studio's bundled JBR works):
```powershell
$env:JAVA_HOME = "C:\Program Files\Android\Android Studio\jbr"
cd android
.\gradlew.bat assembleRelease          # → app\build\outputs\apk\release\app-release.apk
```
`android/local.properties` must point `sdk.dir` at your SDK. Oboe is downloaded from Google Maven by Gradle.

## How it keeps latency low

- **Capture:** WASAPI exclusive, event-driven, MMCSS "Pro Audio" at critical priority, the device's minimum
  period. The capture thread converts samples straight into the outgoing packet (no intermediate copies,
  no allocation, lock-free rings to other threads). Falls back to shared mode (IAudioClient3 low-latency
  period when the driver supports it) only if exclusive fails.
- **Network:** one UDP packet per 64 frames (1.33 ms at 48 kHz), 16-bit PCM, no codec. Each packet repeats the
  previous block (`--redundancy 1`), so a single lost packet costs no audio and no wait for retransmission.
  Packets are registered with qWAVE as voice traffic, which asks Windows to mark them for Wi-Fi WMM voice
  priority. Whether the mark is applied depends on Windows policy and the AP; it is not verified here.
- **Receiver:** sample-indexed lock-free jitter buffer; AAudio low-latency/exclusive via Oboe at the device's
  native rate. The playout keeps a small safety margin above the worst recent network delay. It shrinks
  the buffer by playing up to 0.5 % fast, or with a 2 ms crossfade jump, and grows it on underrun. Clock drift
  between the PC's ADC and the phone's DAC is measured (least-squares) and corrected by resampling
  (cubic Hermite, also used when the phone runs at 44.1 kHz). Lost audio is concealed with a 2 ms fade.
  Volume and mute ramp over 5 ms, a −1 dBFS peak limiter protects hearing, and losing the connection
  fades to silence and resynchronises when audio returns. Unplugging the earphones mutes playback (so it
  doesn't jump to the speaker).
- **Android service:** foreground media-playback service, Wi-Fi low-latency lock, partial wake lock,
  binds to the network that routes to the transmitter so an offline Wi-Fi isn't abandoned for mobile data.

## Measured results

All on this development setup (2026-12-11). PC: PreSonus AudioBox USB 96, Windows 11. Phone: realme X
(RMX1901, Android 11).

| What | Result | How |
|---|---|---|
| Capture device period | **3.00 ms** (144 frames). Requests for 32/64/128 frames all get 144: the driver's WASAPI minimum. | WASAPI exclusive, int16 48 kHz |
| Capture glitches | 0 in all runs (≈ 67,000 packets per run) | device position tracking |
| Packet age at send (from driver timestamp) | median 0.03 ms, p99 1.03 ms, max 1.93 ms | vmon-tx summary |
| PC loopback network (localhost) | 0 loss, 0 reordering, jitter 0.054 ms, transit p50 0.075 ms; received test tone continuous (no gaps or clicks) | vmon-rx |
| Latency analyser accuracy | error ≤ 0.003 ms on synthetic delays incl. inverted polarity | `vmon-latency selftest` |
| Phone output path | AAudio **shared** FAST track (MMAP not offered by this phone), burst 192 frames (4 ms), buffer 384 (8 ms). **Android-reported output latency 29–32 ms** (speaker) | app stats + `dumpsys media.audio_flinger` |
| PC → phone over USB tethering | one-way p50 1.38 ms, p95 2.23 ms, p99 3.23 ms; 0–2 lost of ≈ 66,000 | app clock-sync estimate |
| Jitter buffer over USB tethering | Balanced ≈ 12–22 ms; Ultra-low ≈ 8–13 ms with more underruns | app stats |
| Clock drift PC ↔ phone | ≈ −36 ppm, tracked automatically | app stats |

**Important findings:**

1. **This phone can't reach the < 10 ms target.** Its output path alone reports ≈ 30 ms. That latency is in
   Android's audio HAL, not in the app. Hitting single-digit milliseconds needs a phone that offers AAudio
   **MMAP exclusive** output; the app's stats screen shows `mmap`/`exclusive` for each phone. Test candidate
   phones before buying several.
2. **The USB tether link delivers packets in 10–20 ms bursts** (confirmed with kernel receive timestamps,
   so it isn't the app's receive thread). That forces the jitter buffer up. Wi-Fi wasn't testable here: the
   phone and PC were on different networks. Measure your Wi-Fi with the steps in LATENCY_TESTING.md.
3. Receiver-side estimate on this phone over USB (Balanced): ≈ 3 ms capture + ≈ 1.4 ms network + 12–22 ms
   buffer + ≈ 30 ms output ≈ **45–55 ms. This is an estimate, not a measurement.** Measure the real number with
   `vmon-tx --measure`.

## Limitations / not done yet

- **ASIO is not implemented.** No ASIO driver is installed on the development PC to test with, and the
  Steinberg ASIO SDK has its own licence (see DEPENDENCIES.md). WASAPI exclusive is used instead. For the
  AudioBox, ASIO (PreSonus Universal Control) may allow periods below WASAPI's 3 ms.
- Real Wi-Fi performance and true end-to-end latency are still to be measured (Phase 4).
- No automatic discovery yet: you type the PC's IP (discovery is Phase 7).
- One transmitter mix to all phones; per-musician mixes are Phase 6.
- Gradle wrapper for Windows only (`gradlew.bat`).

## Licence

[MIT](LICENSE). Third-party components and their licences are listed in [docs/DEPENDENCIES.md](docs/DEPENDENCIES.md).
