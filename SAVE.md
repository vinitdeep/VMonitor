# V Monitor: status (read this first)

Last updated 2026-12-12. GitHub: PUBLIC repo vinitdeep/VMonitor (MIT) (main), release v0.1.0 has the exe zip + APK.

## Done
- Phase 1 Windows transmitter `vmon-tx` (WASAPI exclusive, MMCSS, UDP, redundancy, live stats, loopback e2e
  measurement), `vmon-rx`, `vmon-latency`, `vmon-playout-sim`. Build: `windows\build.ps1` → `windows\bin`.
- Phase 2 Android app `com.vmonitor.app` (Oboe 1.11.2, NDK 27). Build: `android\gradlew.bat assembleRelease`
  with JAVA_HOME = Android Studio JBR. APK: `android\app\build\outputs\apk\release\app-release.apk`.
- PC → realme X tested end to end over USB tethering with live AudioBox input: plays, stats work, mute,
  mode switch, signal-loss state, disconnect. Results in README "Measured results".

- 2026-12-12 Automatic discovery (spec: "add discovery after the prototype works"): Discover (type 5,
  broadcast) / Announce (type 6, unicast reply) in `common/vmon_protocol.h`, docs/PROTOCOL.md. vmon-tx
  answers and prints its IPs; `vmon-rx --discover [sec]` / `--server auto`; app `Discovery.kt` + list in
  MainActivity (tap to connect, follows a known transmitter name to a new IP). Also fixed the Android 15
  edge-to-edge overlap (safeDrawingPadding). TESTED: PC (2 transmitters, different ports) + emulator
  (found via direct query to 10.0.2.2, tap → Playing, 0 loss) + realme X on AirFiber_5G Wi-Fi: found by
  BROADCAST with the IP field empty, tap → Playing, 0 lost, "1 listener" shown correctly. PASSED. Emulator note: its virtual Wi-Fi can't reach 10.0.2.2, test with `svc wifi disable`.
  No new GitHub release yet (v0.1.0 has no discovery): v0.2.0 waiting for the user's OK.

## Key findings
- 2026-12-11 MEASURED e2e (acoustic, phone speaker → mic on AudioBox in 2): Wi-Fi AirFiber_5G Balanced median
  66.9 ms (p95 72.2), Stable 75.3 ms (p95 78.2, 0 underruns); USB Balanced 56.5 ms. Phone Wi-Fi IP was
  192.168.31.224, PC 192.168.31.231; phone found PC via Hello (firewall allow rules for vmon-tx exist).
- Packet bursts 10–28 ms on the phone on BOTH Wi-Fi and USB; PC send timing fine; --no-qos no change →
  suspect realme X driver/power saving. Test the realme 11 Pro+ next.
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
0. Release v0.2.0 (exe zip + APK) once the user says OK.
1. Test a second phone (realme 11 Pro+): MMAP? same packet bursts?
2. Earphone output via cable into AudioBox input 2 (more reliable than speaker→mic; many chirps were missed).
3. Investigate the packet bursts (phone Wi-Fi power save / driver).
4. ASIO backend (PreSonus driver) for < 3 ms capture; soak/failure tests; discovery; per-musician mixes.
