# V Monitor: low-latency wireless in-ear monitoring

A Windows PC captures a live input (mixer, interface or mic) and sends it as raw PCM over UDP on a
local network to Android phones, which play it on wired earphones. No cloud, no internet, no HTTP/TCP
for audio, no paid services.

```
 audio interface ──WASAPI exclusive──> vmon-tx.exe ──UDP 47800/47801──> V Monitor app ──AAudio (Oboe)──> earphones
                                       (Windows, C++)     local Wi-Fi     (Kotlin UI + C++ NDK engine)
```

Status as of 2026-12-11: **Phase 1 (Windows transmitter) and Phase 2 (Android receiver) work end to end**,
tested PC → phone over **5 GHz Wi-Fi** and USB with live input. **Measured end-to-end latency on the test phone
(realme X) over Wi-Fi: median 67 ms (Balanced) / 75 ms (Stable)**, most of it the phone's own audio output.
See [Measured results](#measured-results).

**Download:** the ready-to-run Windows tools (zip) and the Android APK are on the
[Releases page](https://github.com/vinitdeep/VMonitor/releases).

## Screenshots

All real captures from a live session (2026-12-11): AudioBox USB 96 input on the PC, realme X phone
connected over USB tethering.

**Windows transmitter.** `vmon-tx` capturing in WASAPI exclusive mode (3 ms period) and sending 750
packets/s. The phone appears under *Receivers* with its own report: buffer, output latency, network
delay, loss, underruns, drift and output route.

![Windows transmitter live console](docs/screenshots/windows-transmitter.png)

**Choosing the input.** `vmon-tx --list` shows every capture device (and playback devices for `--loopback`).

![vmon-tx device list](docs/screenshots/windows-device-list.png)

**Android receiver.** Left: playing, with the warning that the phone speaker is in use instead of
earphones, volume, mute and latency modes. Right: live receiver statistics.

<p>
<img src="docs/screenshots/android-playing.png" width="300" alt="V Monitor app playing">
&nbsp;
<img src="docs/screenshots/android-statistics.png" width="300" alt="V Monitor app statistics">
</p>

**Finding the PC.** Running transmitters are listed with their name, address, format and listener count;
tap one to connect. (realme X on 5 GHz Wi-Fi, found by broadcast with no IP typed; `vmon-tx --source tone
--name "Studio PC"`, one PC test receiver attached.)

<img src="docs/screenshots/android-discovery.png" width="300" alt="V Monitor transmitter list">

## How it works

### In plain words

1. **The PC listens to your mixer.** Plug the monitor mix (or any source) into an audio interface input.
   `vmon-tx` opens the interface in *exclusive* mode, so Windows doesn't mix, resample or buffer it, and
   reads it in tiny 3 ms chunks.
2. **It cuts the audio into small packets.** Every 64 samples (1.33 ms of audio) become one network
   packet: raw 16-bit sound, no compression, so no encoding delay. Each packet also carries a copy of the
   previous chunk, so one lost packet doesn't cause a gap.
3. **The packets go straight to each phone over Wi-Fi.** Plain UDP on your local network: no internet,
   no server, no retransmission waits. The app finds transmitters by broadcasting a tiny "discover"
   packet on the local network; every running `vmon-tx` answers with its name and format. A phone then
   joins by sending "hello" to that PC five times a second. The PC sends audio to every phone that is saying hello, and the hello messages carry
   each phone's statistics back to the PC console.
4. **The phone keeps just enough audio in reserve.** Wi-Fi delivers packets unevenly, so the app holds a
   small *jitter buffer*. It continuously measures the worst recent delay and keeps the buffer only that
   big plus a small margin (pick *Ultra-low*, *Balanced* or *Stable*). If the network gets worse it
   grows; when it calms down it shrinks again by playing very slightly faster (inaudible).
5. **It corrects for clock drift.** The PC's interface and the phone run on separate crystal clocks that
   differ by tens of parts per million. Left alone, the buffer would slowly empty or overflow. The app
   measures the difference and resamples by exactly that amount.
6. **It plays through Android's fastest audio path.** The app requests Android's low-latency mode
   (AAudio via Google's Oboe library) at the phone's own sample rate. Before the sound reaches your
   ears it applies volume, a safety limiter at −1 dBFS, and smooth fades for mute, dropouts and loss of
   connection, so there are no loud pops.
7. **It stays running.** A foreground service with Wi-Fi and wake locks keeps audio going with the screen
   off. Unplugging the earphones mutes playback instead of switching to the speaker. If the PC
   disappears the app fades to silence, shows *Signal lost* and reconnects automatically.

### Where the latency goes

```
 sound in ─► ADC ─► capture period ─► packet ─► network ─► jitter buffer ─► Android output ─► DAC ─► ears
                     3 ms (AudioBox)   1.3 ms   1-3 ms*    adaptive          phone-dependent
                                                           (2-20+ ms)        (realme X ≈ 30 ms)
 * clock-sync estimate. The total from input to phone speaker was measured acoustically (see Measured results).
```

The PC side and the network are a few milliseconds. The two big variables are the network's worst
moments, which size the jitter buffer, and the phone's output path. Measure the real total with the
loopback test ([docs/LATENCY_TESTING.md](docs/LATENCY_TESTING.md)); don't trust ping or any single
estimate.

## What is in the box

The `.exe` files and the APK come from the [Releases page](https://github.com/vinitdeep/VMonitor/releases) or from building the source (below).

| Path | What |
|---|---|
| `vmon-tx.exe` | Transmitter: WASAPI exclusive capture → UDP. Live meters, per-receiver stats, loopback latency test. |
| `vmon-rx.exe` | PC test receiver: loss, reordering, RFC 3550 jitter, transit, drift; can record what it receives to WAV. `--discover` lists transmitters on the network; `--server auto` connects to the first one found. |
| `vmon-latency.exe` | Offline latency analyser for 2-channel recordings + self-test. |
| `vmon-playout-sim.exe` | Runs the Android playout code (jitter buffer, drift, concealment) on the PC against simulated networks. |
| `VMonitor-<version>.apk` | The Android receiver app (`com.vmonitor.app`). |
| `common/` | Wire protocol and lock-free helpers shared by both sides. |
| `docs/` | [PROTOCOL.md](docs/PROTOCOL.md), [LATENCY_TESTING.md](docs/LATENCY_TESTING.md), [DEPENDENCIES.md](docs/DEPENDENCIES.md). |

## Requirements

- **PC:** Windows 10/11 x64. Any WASAPI capture device; a USB/PCIe audio interface is best.
- **Phone:** Android 8.0+ (API 26). Wired earphones (3.5 mm or USB-C DAC). The app warns about Bluetooth and the speaker.
- **Network:** PC and phones on the **same** local network. A dedicated 5 GHz access point used only for
  monitoring, with the PC on Ethernet to that AP, is strongly recommended. Internet is not needed.

## Install

### Windows transmitter
Download `vmon-windows-x64-<version>.zip` from Releases and unzip it anywhere. The `.exe` files are self-contained (static MSVC runtime). Run `vmon-tx.exe` from a terminal.

The first time it runs, Windows Firewall may ask to allow `vmon-tx` on private networks. Allow it. Or add a rule
yourself from an **administrator** PowerShell:
```powershell
New-NetFirewallRule -DisplayName "V Monitor UDP" -Direction Inbound -Protocol UDP -LocalPort 47800 -Action Allow -Profile Private
```
If you use a VPN client (NordVPN etc.), enable its "allow LAN / local network" option, or disconnect it while monitoring.

### Android receiver
```powershell
adb install -r VMonitor-0.2.0.apk
```
(or copy the APK to the phone and open it; allow "install unknown apps"). The release APK is signed with the
Android debug key. That's fine for sideloading but not for the Play Store.

## Run it

1. List capture devices:
   ```
   vmon-tx --list
   ```
2. Start the transmitter on your interface (index or part of its name):
   ```
   vmon-tx --device "AudioBox" --channels 1 --channel 1 --buffer 64 --frames 64 --redundancy 1
   ```
   Stereo: `--channels 2 --channel 1` sends inputs 1+2. Test without an input: `--source tone`.
3. On the phone: open **V Monitor**. Running transmitters appear under **Transmitters on this network**
   (name, address, format, how many phones are listening); tap one. If none shows up (some access points
   block broadcasts), type the PC's IP (the transmitter prints its addresses at startup) and tap **Connect**.
   The app remembers the transmitter by name, so it follows the PC to a new IP after a DHCP change. The status turns
   **Playing** and the transmitter console shows the receiver with its buffer, latency, loss and underruns.
4. Pick a latency mode: **Ultra-low** (smallest buffer, expect dropouts on a busy network), **Balanced**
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

## Technical details: how latency is kept low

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
| Wi-Fi link (AirFiber_5G, 5220 MHz, RSSI −40 dBm, 866 Mbit/s; PC on Ethernet) | ping PC → phone 1–2 ms, 0 % loss; 0 audio packets lost; phone found the PC by itself (no `--client`) | ping, vmon-tx |

### End-to-end latency (measured)

Acoustic loopback: `vmon-tx --measure --return-channel 2`. A chirp is injected into the capture stream; a mic
on AudioBox input 2 hears the phone's **speaker** play it; both are timed on the AudioBox clock. Includes
everything from capture to sound in the air (a few cm of air ≈ 0.1–0.3 ms; the input ADC is not included).

| Link | Mode | n | Median | p95 | p99 | Min–max | Dropouts (buffer underruns) |
|---|---|---|---|---|---|---|---|
| **Wi-Fi 5 GHz** | Balanced | 92 | **66.9 ms** | 72.2 | 74.3 | 48.8–74.3 | ≈ 1 every 2–5 s |
| **Wi-Fi 5 GHz** | Stable | 123 | **75.3 ms** | 78.2 | 78.3 | 59.4–78.3 | **0** after settling (≈ 2 min) |
| USB tethering | Balanced | 52 | 56.5 ms | 60.3 | 60.4 | 47.8–60.4 | 12 in 2 min |
| USB tethering | Ultra-low | 10 | 52.2 ms | 57.6 | 57.6 | 48.2–57.6 | 43 in 100 s |

On this phone: use **Stable** on Wi-Fi for clean audio (+8 ms) and Balanced only if occasional clicks are acceptable.

**Important findings:**

1. **This phone can't reach the < 10 ms target.** Its output path alone reports ≈ 30 ms. That latency is in
   Android's audio HAL, not in the app. Hitting single-digit milliseconds needs a phone that offers AAudio
   **MMAP exclusive** output; the app's stats screen shows `mmap`/`exclusive` for each phone. Test candidate
   phones before buying several.
2. **Packets reach this phone's sockets in 10–28 ms bursts, over both Wi-Fi and USB.** Kernel receive
   timestamps show the same gaps, so the app's receive thread isn't the cause. The PC sends on time
   (packet age at send p99 1 ms), and switching qWAVE QoS off made no difference. The bursts appear between
   the PC's network stack and the phone's socket; the realme X's network driver or power saving is the main
   suspect (same pattern on two different links). The jitter buffer has to cover them (≈ 20–36 ms), so this
   is the second-largest part of the latency. Testing a second phone will show whether it is
   phone-specific.

## Limitations / not done yet

- **ASIO is not implemented.** No ASIO driver is installed on the development PC to test with, and the
  Steinberg ASIO SDK has its own licence (see DEPENDENCIES.md). WASAPI exclusive is used instead. For the
  AudioBox, ASIO (PreSonus Universal Control) may allow periods below WASAPI's 3 ms.
- Measured on one phone only (realme X, speaker output). Other phones, wired earphones, long soak tests and
  range/roaming tests are still to do (Phase 4).
- Discovery tested 2026-12-12 on the PC (two transmitters on different ports), in the Android 15 emulator, and
  on the realme X over 5 GHz Wi-Fi (found by broadcast with the IP field empty, tap → Playing, 0 loss,
  listener count correct). Networks whose access point drops broadcasts still need the IP typed once.
- One transmitter mix to all phones; per-musician mixes are Phase 6.
- Gradle wrapper for Windows only (`gradlew.bat`).

## Licence

[MIT](LICENSE). Third-party components and their licences are listed in [docs/DEPENDENCIES.md](docs/DEPENDENCIES.md).
