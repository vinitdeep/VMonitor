// vmon-rx: Windows test receiver. Registers with a transmitter exactly like the Android app
// and reports packet loss, reordering, interarrival jitter, one-way transit (clock-sync
// estimate) and the transmitter's sample-clock drift. It does not play audio; it can save
// what it received to a WAV file. Use it to validate the transmitter without a phone.
#include "win_util.h"

#include <mstcpip.h>
#include <mswsock.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "clock_sync.h"
#include "latency_histogram.h"
#include "vmon_protocol.h"
#include "wav_io.h"

using namespace vmon;

namespace {
std::atomic<bool> g_quit{false};
BOOL WINAPI onCtrl(DWORD) {
  g_quit = true;
  return TRUE;
}

struct Found {
  sockaddr_in addr;
  AnnouncePacket a;
};

// Sends a Discover to the limited broadcast address, every interface's subnet broadcast
// address and loopback, then collects Announce replies for `seconds`. Same method as the app.
std::vector<Found> discover(SOCKET s, uint16_t port, double seconds) {
  BOOL on = TRUE;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof on);
  std::vector<uint32_t> targets{INADDR_BROADCAST, INADDR_LOOPBACK};
  INTERFACE_INFO ifs[32];
  DWORD bytes = 0;
  if (WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0, ifs, sizeof ifs, &bytes, nullptr, nullptr) == 0) {
    for (DWORD i = 0; i < bytes / sizeof(INTERFACE_INFO); ++i) {
      if (!(ifs[i].iiFlags & IFF_UP) || (ifs[i].iiFlags & IFF_LOOPBACK)) continue;
      const uint32_t ip = ntohl(ifs[i].iiAddress.AddressIn.sin_addr.s_addr);
      const uint32_t mask = ntohl(ifs[i].iiNetmask.AddressIn.sin_addr.s_addr);
      if (ip == 0 || mask == 0 || mask == 0xFFFFFFFFu) continue;
      const uint32_t bc = ip | ~mask;
      if (std::find(targets.begin(), targets.end(), bc) == targets.end()) targets.push_back(bc);
    }
  }
  std::random_device rd;
  DiscoverPacket d{};
  d.h = makeHeader(PacketType::Discover, sizeof d);
  d.nonce = rd();
  std::vector<Found> found;
  const int64_t end = nowUs() + static_cast<int64_t>(seconds * 1e6);
  int64_t nextSend = 0;
  uint8_t buf[2048];
  while (nowUs() < end && !g_quit.load()) {
    if (nowUs() >= nextSend) {  // repeat: broadcasts over Wi-Fi are sent without retries
      for (uint32_t t : targets) {
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        to.sin_addr.s_addr = htonl(t);
        sendto(s, reinterpret_cast<const char*>(&d), sizeof d, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
      }
      nextSend = nowUs() + 500000;
    }
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(s, &rs);
    timeval tv{0, 50000};
    if (select(0, &rs, nullptr, nullptr, &tv) <= 0) continue;
    sockaddr_in from{};
    int fl = sizeof from;
    const int n = recvfrom(s, reinterpret_cast<char*>(buf), sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (n != static_cast<int>(sizeof(AnnouncePacket)) ||
        peekType(buf, static_cast<size_t>(n)) != static_cast<uint8_t>(PacketType::Announce))
      continue;
    Found f;
    f.addr = from;
    memcpy(&f.a, buf, sizeof f.a);
    f.a.serverName[sizeof f.a.serverName - 1] = '\0';
    if (f.a.nonce != d.nonce) continue;
    // One transmitter answers once per reachable broadcast address: keep one entry per stream,
    // preferring a non-loopback address.
    auto it = std::find_if(found.begin(), found.end(), [&](const Found& x) { return x.a.streamId == f.a.streamId; });
    if (it == found.end()) found.push_back(f);
    else if (ntohl(it->addr.sin_addr.s_addr) >> 24 == 127) *it = f;
  }
  return found;
}
}  // namespace

int main(int argc, char** argv) {
  std::string server = "127.0.0.1", wavPath;
  uint16_t port = kDefaultServerPort, localPort = 0;
  double duration = 0, discoverOnly = 0;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--server") server = next();
    else if (a == "--port") port = static_cast<uint16_t>(atoi(next().c_str()));
    else if (a == "--local-port") localPort = static_cast<uint16_t>(atoi(next().c_str()));
    else if (a == "--duration") duration = atof(next().c_str());
    else if (a == "--wav") wavPath = next();
    else if (a == "--discover") discoverOnly = (i + 1 < argc && argv[i + 1][0] != '-') ? atof(next().c_str()) : 2.0;
    else {
      printf("Usage: vmon-rx --server <ip|auto> [--port %u] [--local-port n] [--duration sec] [--wav out.wav]\n"
             "       vmon-rx --discover [sec]     list transmitters on the local networks and exit\n"
             "       --server auto connects to the first transmitter found.\n",
             kDefaultServerPort);
      return a == "--help" ? 0 : 2;
    }
  }
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  SetConsoleCtrlHandler(onCtrl, TRUE);

  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(localPort);
  if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof local) == SOCKET_ERROR) {
    fprintf(stderr, "bind failed: %d\n", WSAGetLastError());
    return 1;
  }
  BOOL connReset = FALSE;
  DWORD ret = 0;
  WSAIoctl(s, SIO_UDP_CONNRESET, &connReset, sizeof connReset, nullptr, 0, &ret, nullptr, nullptr);
  if (discoverOnly > 0 || server == "auto") {
    const double secs = discoverOnly > 0 ? discoverOnly : 2.0;
    const int64_t ds = nowUs();
    std::vector<Found> found = discover(s, port, secs);
    printf("Discovery: %zu transmitter(s) in %.1f s\n", found.size(), (nowUs() - ds) / 1e6);
    for (const Found& f : found) {
      char ip[32];
      inet_ntop(AF_INET, &f.addr.sin_addr, ip, sizeof ip);
      printf("  %-15s port %u  \"%s\"  %u Hz %s, %u frames/pkt, redundancy %u, %u receiver(s)%s%s, stream %08X\n", ip,
             f.a.serverPort, f.a.serverName, f.a.sampleRate, f.a.channels == 2 ? "stereo" : "mono", f.a.framesPerPacket,
             f.a.redundancy, f.a.clientCount, (f.a.flags & 1) ? ", test signal" : "", (f.a.flags & 2) ? ", measuring" : "",
             f.a.streamId);
    }
    if (discoverOnly > 0) return found.empty() ? 1 : 0;
    if (found.empty()) {
      fprintf(stderr, "no transmitter found\n");
      return 1;
    }
    char ip[32];
    inet_ntop(AF_INET, &found[0].addr.sin_addr, ip, sizeof ip);
    server = ip;
    port = found[0].a.serverPort;
  }
  sockaddr_in srv{};
  srv.sin_family = AF_INET;
  srv.sin_port = htons(port);
  if (inet_pton(AF_INET, server.c_str(), &srv.sin_addr) != 1) {
    fprintf(stderr, "bad server address\n");
    return 2;
  }

  std::random_device rd;
  const uint32_t clientId = rd();
  ClockSync sync;
  WindowedHistogram transit(-20, 180), capToArrival(-20, 180);
  uint64_t received = 0, lost = 0, reordered = 0, dupOrLate = 0, redundantFrames = 0;
  uint32_t expectedSeq = 0, streamId = 0, rate = 0;
  uint8_t channels = 0;
  bool haveSeq = false;
  double jitterUs = 0;
  int64_t prevTransit = 0;
  bool havePrev = false;
  uint64_t newestEnd = 0, baseFrame = 0;
  bool haveBase = false;
  std::vector<int16_t> wav;
  // drift: minimum of (arrival - frame/rate) per 2 s window, first vs latest window
  double firstWinMin = 1e300, curWinMin = 1e300, firstWinTime = 0, curWinTime = 0;
  int64_t winStart = 0;
  int winIndex = 0;
  double driftPpm = 0;

  const int64_t t0 = nowUs();
  int64_t lastHello = 0, lastPrint = t0;
  uint8_t buf[2048];
  printf("vmon-rx: registering with %s:%u ...\n", server.c_str(), port);

  while (!g_quit.load()) {
    const int64_t now = nowUs();
    if (duration > 0 && (now - t0) / 1e6 >= duration) break;
    if (now - lastHello >= kHelloIntervalMs * 1000) {
      HelloPacket h{};
      h.h = makeHeader(PacketType::Hello, sizeof h);
      h.clientId = clientId;
      copyName(h.name, "vmon-rx (PC test)");
      h.packetsReceived = static_cast<uint32_t>(received);
      h.packetsLost = static_cast<uint32_t>(lost);
      h.packetsLate = static_cast<uint32_t>(reordered);
      h.networkJitterMs = static_cast<float>(jitterUs / 1000.0);
      h.rttMs = static_cast<float>(sync.minRttUs() / 1000.0);
      h.transitMedianMs = static_cast<float>(transit.total().median);
      h.outputLatencyMs = -1;
      h.driftPpm = static_cast<float>(driftPpm);
      h.state = received ? 3 : 1;
      h.clientTimeUs = static_cast<uint64_t>(nowUs());
      sendto(s, reinterpret_cast<const char*>(&h), sizeof h, 0, reinterpret_cast<sockaddr*>(&srv), sizeof srv);
      lastHello = now;
    }
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(s, &rs);
    timeval tv{0, 20000};
    if (select(0, &rs, nullptr, nullptr, &tv) > 0) {
      sockaddr_in from{};
      int fl = sizeof from;
      const int n = recvfrom(s, reinterpret_cast<char*>(buf), sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
      const int64_t arr = nowUs();
      const uint8_t type = n > 0 ? peekType(buf, static_cast<size_t>(n)) : 0;
      if (type == static_cast<uint8_t>(PacketType::HelloAck) && n == static_cast<int>(sizeof(HelloAckPacket))) {
        HelloAckPacket a;
        memcpy(&a, buf, sizeof a);
        sync.add(static_cast<int64_t>(a.echoClientTimeUs), static_cast<int64_t>(a.serverRecvTimeUs),
                 static_cast<int64_t>(a.serverSendTimeUs), arr);
      } else if (type == static_cast<uint8_t>(PacketType::Audio) && n >= static_cast<int>(sizeof(AudioHeader))) {
        AudioHeader h;
        memcpy(&h, buf, sizeof h);
        if (n != static_cast<int>(sizeof h + h.frameCount * h.channels * 2u)) continue;
        if (h.streamId != streamId) {
          if (streamId) printf("stream changed %08X -> %08X\n", streamId, h.streamId);
          streamId = h.streamId;
          rate = h.sampleRate;
          channels = h.channels;
          haveSeq = havePrev = haveBase = false;
          wav.clear();
        }
        ++received;
        if (!haveSeq) {
          expectedSeq = h.seq + 1;
          haveSeq = true;
        } else if (h.seq == expectedSeq) {
          ++expectedSeq;
        } else if (static_cast<int32_t>(h.seq - expectedSeq) > 0) {
          lost += h.seq - expectedSeq;
          expectedSeq = h.seq + 1;
        } else {
          ++reordered;
          if (lost) --lost;
        }
        const int64_t tr = arr - static_cast<int64_t>(h.sendTimeUs);
        if (havePrev) jitterUs += (std::fabs(static_cast<double>(tr - prevTransit)) - jitterUs) / 16.0;
        prevTransit = tr;
        havePrev = true;
        if (sync.valid()) {
          transit.add((arr + sync.offsetUs() - static_cast<int64_t>(h.sendTimeUs)) / 1000.0);
          capToArrival.add((arr + sync.offsetUs() - static_cast<int64_t>(h.captureTimeUs)) / 1000.0);
        }
        const uint64_t end = h.firstFrame + h.frameCount;
        if (end <= newestEnd) ++dupOrLate;
        if (h.frameCount > h.newFrames && h.firstFrame < newestEnd) redundantFrames += h.frameCount - h.newFrames;
        newestEnd = std::max(newestEnd, end);
        // drift of the transmitter's sample clock against this PC's QPC
        const double d = arr / 1e6 - static_cast<double>(end) / rate;
        if (!winStart) winStart = arr;
        if (arr - winStart >= 2000000) {
          if (winIndex == 1) {
            firstWinMin = curWinMin;
            firstWinTime = curWinTime;
          } else if (winIndex > 3 && firstWinMin < 1e299) {
            const double dt = curWinTime - firstWinTime;
            if (dt > 0) driftPpm = -(curWinMin - firstWinMin) / dt * 1e6;
          }
          ++winIndex;
          winStart = arr;
          curWinMin = 1e300;
        }
        if (d < curWinMin) {
          curWinMin = d;
          curWinTime = arr / 1e6;
        }
        if (!wavPath.empty()) {
          if (!haveBase) {
            baseFrame = h.firstFrame;
            haveBase = true;
          }
          const size_t maxFrames = static_cast<size_t>(rate) * 600;
          const int16_t* pcm = reinterpret_cast<const int16_t*>(buf + sizeof h);
          for (uint32_t f = 0; f < h.frameCount; ++f) {
            if (h.firstFrame + f < baseFrame) continue;
            const size_t idx = static_cast<size_t>(h.firstFrame + f - baseFrame);
            if (idx >= maxFrames) break;
            if ((idx + 1) * channels > wav.size()) wav.resize((idx + 1) * channels, 0);
            memcpy(&wav[idx * channels], pcm + static_cast<size_t>(f) * h.channels, channels * 2);
          }
        }
      } else if (type == static_cast<uint8_t>(PacketType::Bye)) {
        printf("transmitter said bye\n");
      }
    }
    if (now - lastPrint >= 1000000) {
      const Percentiles t = transit.rotate(), c = capToArrival.rotate();
      printf("[%5.1fs] rx %llu  lost %llu  reordered %llu  dup/late %llu | jitter %.3f ms | rtt %.3f ms | "
             "transit p50 %.3f p95 %.3f p99 %.3f ms | capture->arrival p50 %.3f p99 %.3f ms | drift %+.1f ppm\n",
             (now - t0) / 1e6, (unsigned long long)received, (unsigned long long)lost, (unsigned long long)reordered,
             (unsigned long long)dupOrLate, jitterUs / 1000.0, sync.minRttUs() / 1000.0, t.median, t.p95, t.p99,
             c.median, c.p99, driftPpm);
      fflush(stdout);
      lastPrint = now;
    }
  }

  ByePacket b{};
  b.h = makeHeader(PacketType::Bye, sizeof b);
  b.clientId = clientId;
  sendto(s, reinterpret_cast<const char*>(&b), sizeof b, 0, reinterpret_cast<sockaddr*>(&srv), sizeof srv);
  const Percentiles t = transit.total(), c = capToArrival.total();
  printf("\n--- vmon-rx summary ---\n");
  printf("stream %08X, %u Hz, %u ch\n", streamId, rate, channels);
  printf("packets received %llu, lost %llu (%.3f%%), reordered %llu, redundant frames seen %llu\n",
         (unsigned long long)received, (unsigned long long)lost,
         received + lost ? 100.0 * lost / (received + lost) : 0.0, (unsigned long long)reordered,
         (unsigned long long)redundantFrames);
  printf("interarrival jitter (RFC 3550) %.3f ms, clock-sync rtt %.3f ms\n", jitterUs / 1000.0, sync.minRttUs() / 1000.0);
  printf("one-way transit (estimate)  : median %.3f  p95 %.3f  p99 %.3f  max %.3f ms (n=%llu)\n", t.median, t.p95,
         t.p99, t.max, (unsigned long long)t.count);
  printf("capture->arrival (estimate) : median %.3f  p95 %.3f  p99 %.3f  max %.3f ms\n", c.median, c.p95, c.p99, c.max);
  printf("transmitter sample clock vs this PC: %+.1f ppm\n", driftPpm);
  if (!wavPath.empty() && !wav.empty()) {
    writeWav16(wavPath, rate, channels, wav);
    printf("wrote %s (%.1f s)\n", wavPath.c_str(), wav.size() / static_cast<double>(channels) / rate);
  }
  closesocket(s);
  WSACleanup();
  return 0;
}
