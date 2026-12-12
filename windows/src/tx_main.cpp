// vmon-tx: V Monitor Windows transmitter (Phase 1 command-line).
#include "win_util.h"

#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "tx_engine.h"
#include "wasapi_capture.h"

using namespace vmon;

namespace {

constexpr const char* kVersion = "0.1.0";
std::atomic<bool> g_quit{false};

BOOL WINAPI onCtrl(DWORD) {
  g_quit = true;
  return TRUE;
}

void usage() {
  printf(
      "V Monitor transmitter %s - ultra-low-latency in-ear monitor sender\n\n"
      "Usage: vmon-tx [options]\n"
      "  --list                 list capture (and loopback) devices and exit\n"
      "  --device <n|text>      capture device: index from --list or part of its name (default: Windows default)\n"
      "  --loopback             capture what a playback device is playing (shared mode; --device picks the output)\n"
      "  --shared               use shared mode instead of WASAPI exclusive\n"
      "  --exclusive-only       fail instead of falling back to shared mode\n"
      "  --channels 1|2         mono or stereo (default 1)\n"
      "  --channel <n>          first input channel to send, 1-based (default 1)\n"
      "  --buffer <frames>      requested device period: 32, 64, 128... (default 64; device minimum applies)\n"
      "  --frames <n>           frames per network packet (default 64 = 1.33 ms at 48 kHz)\n"
      "  --redundancy <0-3>     repeat the previous N blocks in every packet (default 1)\n"
      "  --port <n>             UDP port to listen on (default %u)\n"
      "  --client <ip[:port]>   always send to this receiver (repeatable; port default %u)\n"
      "  --source input|tone|click   send the input, a 440 Hz tone, or test chirps\n"
      "  --measure              loopback latency test: sends chirps, analyses --return-channel\n"
      "  --return-channel <n>   input channel wired to the phone's headphone output (1-based)\n"
      "  --measure-count <n>    stop after n measurements (default: run until Ctrl+C)\n"
      "  --csv <file>           write every latency measurement to a CSV file\n"
      "  --no-device            no audio hardware: clock tone/click from the system timer (testing)\n"
      "  --duration <sec>       stop after this many seconds\n"
      "  --name <text>          transmitter name shown on receivers\n"
      "  --no-qos               do not mark packets as voice traffic\n"
      "  --plain                plain log lines instead of the live console view\n",
      kVersion, kDefaultServerPort, kDefaultClientPort);
}

bool parseAddr(const std::string& s, sockaddr_in& out) {
  std::string host = s;
  uint16_t port = kDefaultClientPort;
  const size_t colon = s.rfind(':');
  if (colon != std::string::npos) {
    host = s.substr(0, colon);
    port = static_cast<uint16_t>(atoi(s.c_str() + colon + 1));
  }
  out = {};
  out.sin_family = AF_INET;
  out.sin_port = htons(port);
  return inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1;
}

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
  return s;
}

void printDevices() {
  auto cap = listAudioDevices(false);
  printf("Capture devices:\n");
  for (size_t i = 0; i < cap.size(); ++i)
    printf("  [%zu] %s%s  (native %u Hz, %d ch, %d-bit)\n", i, toUtf8(cap[i].name).c_str(),
           cap[i].isDefault ? "  *default*" : "", cap[i].nativeRate, cap[i].nativeChannels, cap[i].nativeBits);
  auto ren = listAudioDevices(true);
  printf("\nPlayback devices (use with --loopback):\n");
  for (size_t i = 0; i < ren.size(); ++i)
    printf("  [%zu] %s%s  (native %u Hz, %d ch)\n", i, toUtf8(ren[i].name).c_str(), ren[i].isDefault ? "  *default*" : "",
           ren[i].nativeRate, ren[i].nativeChannels);
}

bool resolveDevice(const std::string& sel, bool render, AudioDeviceInfo& out, std::string& err) {
  auto devs = listAudioDevices(render);
  if (devs.empty()) {
    err = "no active audio devices";
    return false;
  }
  if (sel.empty()) {
    for (auto& d : devs)
      if (d.isDefault) {
        out = d;
        return true;
      }
    out = devs[0];
    return true;
  }
  char* end = nullptr;
  const long idx = strtol(sel.c_str(), &end, 10);
  if (end && *end == '\0') {
    if (idx < 0 || idx >= static_cast<long>(devs.size())) {
      err = "device index out of range (see --list)";
      return false;
    }
    out = devs[idx];
    return true;
  }
  for (auto& d : devs)
    if (lower(toUtf8(d.name)).find(lower(sel)) != std::string::npos) {
      out = d;
      return true;
    }
  err = "no device matching \"" + sel + "\" (see --list)";
  return false;
}

std::string meter(float peak, int width) {
  const double db = peak > 1e-6f ? 20.0 * std::log10(peak) : -120.0;
  const int fill = static_cast<int>(std::round(std::clamp((db + 60.0) / 60.0, 0.0, 1.0) * width));
  std::string bar(fill, '#');
  bar += std::string(width - fill, '-');
  char buf[48];
  if (db <= -119)
    snprintf(buf, sizeof buf, "   -inf dBFS");
  else
    snprintf(buf, sizeof buf, " %6.1f dBFS", db);
  return "[" + bar + "]" + buf;
}

const char* routeName(uint8_t r) {
  switch (static_cast<OutputRoute>(r)) {
    case OutputRoute::Wired: return "wired";
    case OutputRoute::Bluetooth: return "BLUETOOTH!";
    case OutputRoute::Speaker: return "speaker";
    case OutputRoute::Usb: return "usb";
    default: return "?";
  }
}

const char* rxStateName(uint8_t s) {
  switch (s) {
    case 1: return "connecting";
    case 2: return "waiting";
    case 3: return "playing";
    case 4: return "signal-lost";
    case 5: return "error";
    default: return "stopped";
  }
}

// Clock for --no-device: produces silent chunks paced by a high-resolution waitable timer.
class TimerClock {
 public:
  bool start(uint32_t sampleRate, uint32_t period, WasapiCapture::Callback cb) {
    rate_ = sampleRate;
    period_ = period;
    cb_ = std::move(cb);
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    stop_ = false;
    thread_ = std::thread([this] { run(); });
    return true;
  }
  void stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    if (timer_) CloseHandle(timer_);
    timer_ = nullptr;
  }

 private:
  void run() {
    const int64_t start = qpcNow();
    uint64_t produced = 0;
    while (!stop_) {
      const double elapsed = (qpcNow() - start) / static_cast<double>(qpcFrequency());
      const uint64_t due = static_cast<uint64_t>(elapsed * rate_);
      while (produced + period_ <= due) {
        CaptureChunk c;
        c.silent = true;
        c.frames = period_;
        c.devicePosition = produced;
        c.qpcPosition100ns = static_cast<uint64_t>(qpcTo(start, 10000000) + produced * 10000000ULL / rate_);
        cb_(c);
        produced += period_;
      }
      LARGE_INTEGER li;
      li.QuadPart = -static_cast<LONGLONG>(period_ * 10000000ULL / rate_ / 2);  // relative, 100 ns units
      SetWaitableTimer(timer_, &li, 0, nullptr, nullptr, FALSE);
      WaitForSingleObject(timer_, 10);
    }
  }
  uint32_t rate_ = 48000, period_ = 64;
  WasapiCapture::Callback cb_;
  HANDLE timer_ = nullptr;
  std::thread thread_;
  std::atomic<bool> stop_{false};
};

}  // namespace

// This PC's IPv4 addresses (for the startup banner), loopback and link-local excluded.
static std::string localIpv4List() {
  std::string out;
  char host[256] = {};
  if (gethostname(host, sizeof host) != 0) return out;
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0) return out;
  for (addrinfo* a = res; a; a = a->ai_next) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(a->ai_addr);
    const uint32_t ip = ntohl(sin->sin_addr.s_addr);
    if ((ip >> 24) == 127 || (ip >> 16) == 0xA9FE) continue;
    char b[32];
    inet_ntop(AF_INET, &sin->sin_addr, b, sizeof b);
    out += " ";
    out += b;
  }
  freeaddrinfo(res);
  return out;
}

int main(int argc, char** argv) {
  CaptureOptions cap;
  TxConfig cfg;
  cfg.redundancy = 1;
  std::string deviceSel;
  int channels = 1, firstChannel = 1, returnChannel = 0;
  bool list = false, noDevice = false, plain = false, measure = false;
  double duration = 0;
  size_t measureCount = 0;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) {
        fprintf(stderr, "missing value for %s\n", a.c_str());
        exit(2);
      }
      return argv[++i];
    };
    if (a == "--help" || a == "-h") {
      usage();
      return 0;
    } else if (a == "--list") list = true;
    else if (a == "--device") deviceSel = next();
    else if (a == "--loopback") cap.loopback = true;
    else if (a == "--shared") cap.exclusive = false;
    else if (a == "--exclusive-only") cap.allowSharedFallback = false;
    else if (a == "--channels") channels = atoi(next().c_str());
    else if (a == "--channel") firstChannel = atoi(next().c_str());
    else if (a == "--buffer") cap.periodFrames = static_cast<uint32_t>(atoi(next().c_str()));
    else if (a == "--frames") cfg.framesPerPacket = static_cast<uint32_t>(atoi(next().c_str()));
    else if (a == "--redundancy") cfg.redundancy = atoi(next().c_str());
    else if (a == "--port") cfg.port = static_cast<uint16_t>(atoi(next().c_str()));
    else if (a == "--client") {
      sockaddr_in addr;
      const std::string v = next();
      if (!parseAddr(v, addr)) {
        fprintf(stderr, "bad --client address: %s\n", v.c_str());
        return 2;
      }
      cfg.staticClients.push_back(addr);
    } else if (a == "--source") {
      const std::string v = next();
      if (v == "input") cfg.source = SourceMode::Input;
      else if (v == "tone") cfg.source = SourceMode::Tone;
      else if (v == "click") cfg.source = SourceMode::Click;
      else {
        fprintf(stderr, "--source must be input, tone or click\n");
        return 2;
      }
    } else if (a == "--measure") measure = true;
    else if (a == "--return-channel") returnChannel = atoi(next().c_str());
    else if (a == "--measure-count") measureCount = static_cast<size_t>(atoi(next().c_str()));
    else if (a == "--csv") cfg.csvPath = next();
    else if (a == "--no-device") noDevice = true;
    else if (a == "--duration") duration = atof(next().c_str());
    else if (a == "--name") cfg.serverName = next();
    else if (a == "--no-qos") cfg.qos = false;
    else if (a == "--plain") plain = true;
    else {
      fprintf(stderr, "unknown option %s (see --help)\n", a.c_str());
      return 2;
    }
  }

  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (list) {
    printDevices();
    return 0;
  }
  if (channels < 1 || channels > 2 || firstChannel < 1) {
    fprintf(stderr, "--channels must be 1 or 2 and --channel >= 1\n");
    return 2;
  }
  if (measure) {
    cfg.source = SourceMode::Click;
    if (returnChannel < 1) {
      fprintf(stderr, "--measure needs --return-channel <n> (the input wired to the phone's headphone output)\n");
      return 2;
    }
    if (noDevice) {
      fprintf(stderr, "--measure needs a real input device\n");
      return 2;
    }
  }
  if (noDevice && cfg.source == SourceMode::Input) cfg.source = SourceMode::Tone;
  cfg.sendChannels.clear();
  for (int c = 0; c < channels; ++c) cfg.sendChannels.push_back(firstChannel - 1 + c);
  cfg.returnChannel = measure ? returnChannel - 1 : -1;
  cap.minChannels = static_cast<uint16_t>(std::max(firstChannel - 1 + channels, measure ? returnChannel : 0));

  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    fprintf(stderr, "WSAStartup failed\n");
    return 1;
  }
  SetConsoleCtrlHandler(onCtrl, TRUE);
  const bool live = !plain && enableVirtualTerminal();

  WasapiCapture capture;
  TimerClock timerClock;
  CaptureFormat fmt;
  std::string err, devName = "(none - system timer)", mode;
  if (noDevice) {
    fmt.sampleRate = cap.sampleRate;
    fmt.channels = static_cast<uint16_t>(cap.minChannels);
    fmt.kind = SampleKind::Int16;
    fmt.bytesPerSample = 2;
    fmt.bytesPerFrame = static_cast<uint16_t>(2 * fmt.channels);
    char buf[64];
    snprintf(buf, sizeof buf, "TIMER clock, %u-frame chunks", cap.periodFrames);
    mode = buf;
  } else {
    AudioDeviceInfo dev;
    if (!resolveDevice(deviceSel, cap.loopback, dev, err)) {
      fprintf(stderr, "Error: %s\n", err.c_str());
      return 1;
    }
    cap.deviceId = dev.id;
    if (!capture.open(cap, err)) {
      fprintf(stderr, "Error opening \"%s\": %s\n", toUtf8(dev.name).c_str(), err.c_str());
      return 1;
    }
    fmt = capture.format();
    devName = toUtf8(capture.deviceName());
    mode = capture.modeDescription();
  }

  TxEngine engine;
  if (!engine.init(cfg, fmt, err)) {
    fprintf(stderr, "Error: %s\n", err.c_str());
    return 1;
  }
  engine.startThreads();
  auto onChunk = [&engine](const CaptureChunk& c) { engine.onCapture(c); };
  if (noDevice) {
    timerClock.start(fmt.sampleRate, cap.periodFrames, onChunk);
  } else if (!capture.start(onChunk, err)) {
    fprintf(stderr, "Error: %s\n", err.c_str());
    return 1;
  }

  const char* srcName = cfg.source == SourceMode::Input ? "live input" : cfg.source == SourceMode::Tone ? "440 Hz test tone" : "test chirps";
  printf("V Monitor TX %s\n", kVersion);
  printf("Device : %s\n", devName.c_str());
  printf("Mode   : %s\n", mode.c_str());
  printf("Format : %u Hz, %u ch, %s (%u valid bits)%s\n", fmt.sampleRate, fmt.channels, sampleKindName(fmt.kind),
         fmt.validBits, noDevice ? "" : "");
  if (!noDevice)
    printf("Device : min period %.2f ms, default %.2f ms, driver stream latency %.2f ms\n", capture.minPeriodMs(),
           capture.defaultPeriodMs(), capture.streamLatencyMs());
  if (!noDevice)
    printf("Capture: Windows-side capture latency is at least one device period (%.2f ms) plus converter/USB delay;\n"
           "         only a loopback test (--measure) measures the real total.\n",
           1000.0 * capture.periodFrames() / fmt.sampleRate);
  if (!capture.warning().empty()) printf("WARNING: %s\n", capture.warning().c_str());
  printf("Send   : %s ch %d%s, %u frames/packet (%.2f ms), redundancy %d, source: %s\n",
         channels == 1 ? "mono" : "stereo", firstChannel, channels == 2 ? ("-" + std::to_string(firstChannel + 1)).c_str() : "",
         cfg.framesPerPacket, 1000.0 * cfg.framesPerPacket / fmt.sampleRate, cfg.redundancy, srcName);
  printf("Network: UDP port %u, stream id %08X. Phones find this PC automatically (discovery),\n"
         "         or type one of its addresses:%s\n", cfg.port, engine.streamId(), localIpv4List().c_str());
  if (measure) printf("Measure: chirp every %.1f s, return on input channel %d\n", cfg.clickIntervalSec, returnChannel);
  printf("Press Ctrl+C to stop.\n\n");
  fflush(stdout);

  const int64_t t0 = nowUs();
  int64_t lastWindow = t0;
  Percentiles ageWin;
  uint64_t lastPackets = 0;
  int64_t lastRate = t0;
  double pps = 0;
  bool firstFrame = true;
  int restarts = 0;

  while (!g_quit.load()) {
    Sleep(live ? 250 : 1000);
    const int64_t now = nowUs();
    if (duration > 0 && (now - t0) / 1e6 >= duration) break;
    if (now - lastWindow >= 2000000) {
      ageWin = engine.captureAgeWindow();
      lastWindow = now;
    }
    if (now - lastRate >= 1000000) {
      const uint64_t p = engine.packetsBuilt();
      pps = (p - lastPackets) / ((now - lastRate) / 1e6);
      lastPackets = p;
      lastRate = now;
    }
    // Device lost (unplugged, driver reset): try to reopen every 2 s.
    if (!noDevice && capture.failed()) {
      std::string why = capture.failure();
      capture.close();
      std::string e2;
      Sleep(2000);
      if (capture.open(cap, e2) && capture.format().sampleRate == fmt.sampleRate &&
          capture.format().channels == fmt.channels && capture.format().kind == fmt.kind && capture.start(onChunk, e2)) {
        ++restarts;
        printf("Capture restarted after: %s\n", why.c_str());
      } else {
        printf("Capture failed (%s); retrying... %s\n", why.c_str(), e2.c_str());
        continue;
      }
    }

    const MeasureView mv = engine.measurement();
    if (measureCount && mv.stats.count >= measureCount) break;
    const auto clients = engine.clients();
    float peaks[2] = {engine.takePeak(0), engine.takePeak(1)};
    const float retPeak = engine.takeReturnPeak();
    const double ppm = engine.deviceClockPpm();

    if (live) {
      std::string o;
      char line[512];
      o += firstFrame ? "\x1b[s" : "\x1b[u";  // save / restore cursor: redraw block in place
      firstFrame = false;
      snprintf(line, sizeof line, "Uptime %.0f s | %.0f packets/s | sent %llu | send errors %llu | QoS %s\x1b[K\n",
               (now - t0) / 1e6, pps, (unsigned long long)engine.packetsSent(), (unsigned long long)engine.sendErrors(),
               engine.qosStatus().c_str());
      o += line;
      for (int c = 0; c < channels; ++c) {
        snprintf(line, sizeof line, "Level ch%d %s\x1b[K\n", firstChannel + c, meter(peaks[c], 40).c_str());
        o += line;
      }
      if (measure) {
        snprintf(line, sizeof line, "Return ch%d %s\x1b[K\n", returnChannel, meter(retPeak, 40).c_str());
        o += line;
      }
      snprintf(line, sizeof line,
               "Capture glitches %llu | dropped frames %llu | clipped samples %llu | restarts %d | device clock %+.1f ppm vs QPC\x1b[K\n",
               (unsigned long long)engine.glitches(), (unsigned long long)engine.gapFrames(),
               (unsigned long long)engine.clipped(), restarts, ppm);
      o += line;
      snprintf(line, sizeof line,
               "Packet age at send (since driver timestamp of its oldest sample, last 2 s): median %.2f ms  p95 %.2f  p99 %.2f  max %.2f\x1b[K\n",
               ageWin.median, ageWin.p95, ageWin.p99, ageWin.max);
      o += line;
      snprintf(line, sizeof line, "Receivers: %zu   (discovery replies: %llu)\x1b[K\n", clients.size(),
               (unsigned long long)engine.discoverReplies());
      o += line;
      for (const auto& c : clients) {
        if (c.hasStats) {
          const HelloPacket& s = c.stats;
          snprintf(line, sizeof line,
                   "  %-21s %-14.14s %-11s rtt %5.1f ms | jbuf %5.2f ms | out %5.1f ms | net %5.2f ms jit %4.2f | lost %u late %u | underruns %u xruns %u | drift %+6.1f ppm | %s%s\x1b[K\n",
                   c.address.c_str(), c.name.c_str(), rxStateName(s.state), s.rttMs, s.jitterBufferMs,
                   s.outputLatencyMs, s.transitMedianMs, s.networkJitterMs, s.packetsLost, s.packetsLate, s.underruns,
                   s.xruns, s.driftPpm, routeName(s.outputRoute), s.muted ? " MUTED" : "");
        } else {
          snprintf(line, sizeof line, "  %-21s (static, no reply yet) sent %llu\x1b[K\n", c.address.c_str(),
                   (unsigned long long)c.packetsSent);
        }
        o += line;
      }
      if (measure) {
        if (mv.any)
          snprintf(line, sizeof line,
                   "END-TO-END (loopback): last %.2f ms (ncc %.2f) | %s | misses %zu\x1b[K\n", mv.lastMs, mv.lastNcc,
                   formatStats(mv.stats).c_str(), mv.misses);
        else
          snprintf(line, sizeof line, "END-TO-END (loopback): waiting for first chirp to return (misses %zu, last ncc %.2f)\x1b[K\n",
                   mv.misses, mv.lastNcc);
        o += line;
      }
      o += "\x1b[J";
      fputs(o.c_str(), stdout);
      fflush(stdout);
    } else {
      printf("[%6.1fs] pkts %llu (%.0f/s) err %llu | lvl %.1f dBFS | age p50 %.2f p99 %.2f ms | glitch %llu | rx %zu",
             (now - t0) / 1e6, (unsigned long long)engine.packetsSent(), pps, (unsigned long long)engine.sendErrors(),
             peaks[0] > 1e-6f ? 20 * std::log10(peaks[0]) : -120.0, ageWin.median, ageWin.p99,
             (unsigned long long)engine.glitches(), clients.size());
      for (const auto& c : clients)
        if (c.hasStats)
          printf(" | %s jb %.2f out %.1f lost %u under %u", c.address.c_str(), c.stats.jitterBufferMs,
                 c.stats.outputLatencyMs, c.stats.packetsLost, c.stats.underruns);
      if (measure) printf(" | e2e %s miss %zu", mv.any ? formatStats(mv.stats).c_str() : "-", mv.misses);
      printf("\n");
      fflush(stdout);
    }
  }

  if (noDevice)
    timerClock.stop();
  else
    capture.close();  // release COM objects before CoUninitialize
  const Percentiles age = engine.captureAgeTotal();
  const MeasureView mv = engine.measurement();
  engine.stop();

  printf("\n--- Summary ---\n");
  printf("Packets built %llu, sent %llu, send errors %llu, capture glitches %llu, dropped frames %llu\n",
         (unsigned long long)engine.packetsBuilt(), (unsigned long long)engine.packetsSent(),
         (unsigned long long)engine.sendErrors(), (unsigned long long)engine.glitches(),
         (unsigned long long)engine.gapFrames());
  printf("Packet age at send (since driver timestamp): median %.2f ms, p95 %.2f, p99 %.2f, max %.2f (n=%llu)\n", age.median, age.p95, age.p99,
         age.max, (unsigned long long)age.count);
  if (measure) {
    printf("End-to-end latency (physical loopback): %s, misses %zu\n",
           mv.any ? formatStats(mv.stats).c_str() : "no successful measurements", mv.misses);
    if (!cfg.csvPath.empty()) printf("Measurements written to %s\n", cfg.csvPath.c_str());
  }
  fflush(stdout);
  WSACleanup();
  CoUninitialize();
  return 0;
}
