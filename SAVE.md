# V Monitor: status (read this first)

Last updated 2026-12-11. GitHub: PUBLIC repo vinitdeep/VMonitor (MIT) (main), release v0.1.0 has the exe zip + APK.

## Done
- Phase 1 Windows transmitter `vmon-tx` (WASAPI exclusive, MMCSS, UDP, redundancy, live stats, loopback e2e
  measurement), `vmon-rx`, `vmon-latency`, `vmon-playout-sim`. Build: `windows\build.ps1` → `windows\bin`.
- Phase 2 Android app `com.vmonitor.app` (Oboe 1.11.2, NDK 27). Build: `android\gradlew.bat assembleRelease`
  with JAVA_HOME = Android Studio JBR. APK: `android\app\build\outputs\apk\release\app-release.apk`.
- PC → realme X tested end to end over USB tethering with live AudioBox input: plays, stats work, mute,
  mode switch, signal-loss state, disconnect. Results in README "Measured results".

## Key findings
- AudioBox WASAPI minimum period = 3.00 ms (144 frames); 32/64/128 requests all become 144.
- realme X: no MMAP; AAudio shared FAST track; output latency ≈ 30 ms (HAL). Can't do < 10 ms.
- USB tether delivers packets in 10–20 ms bursts (kernel timestamps confirm), so the jitter buffer is
  12–22 ms. Wi-Fi untested: phone (JioFiber) and PC (192.168.31.x) are on different networks.

## Test setup notes
- Test phone: realme X. USB tether: `adb shell svc usb setFunctions rndis` → PC "Ethernet 3"
  192.168.147.8, phone 192.168.147.172. Restore with `svc usb setFunctions ptp`. Tethering adds a second
  default route on the PC, so keep tests short.
- Phone Wi-Fi was off originally. Leave it off after tests (`adb shell svc wifi disable`).
- The user's PhoneDeck uses `adb reverse tcp:7341`. Don't remove it.
- Git Bash: use `MSYS_NO_PATHCONV=1` for `/sdcard` paths; screencap via bash `exec-out` (PowerShell
  corrupts binary).

## Next (Phase 4+)
1. Put phone + PC on one network (dedicated 5 GHz AP, PC on Ethernet) and measure Wi-Fi.
2. Loopback cable phone out → AudioBox input 2; `vmon-tx --measure --return-channel 2` per mode.
3. Try a phone with AAudio MMAP exclusive (stats screen shows mmap/exclusive).
4. ASIO backend (PreSonus driver) for < 3 ms capture; soak/failure tests; discovery; per-musician mixes.
