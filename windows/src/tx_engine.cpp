#include "tx_engine.h"

#include <mstcpip.h>
#include <mswsock.h>
#include <qos2.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>

namespace vmon {

namespace {

constexpr double kTwoPi = 6.283185307179586;

void atomicMaxFloat(std::atomic<uint32_t>& a, float v) {
  uint32_t bits;
  memcpy(&bits, &v, 4);  // non-negative floats order like their bit patterns
  uint32_t cur = a.load(std::memory_order_relaxed);
  while (bits > cur && !a.compare_exchange_weak(cur, bits, std::memory_order_relaxed)) {
  }
}

float takeFloat(std::atomic<uint32_t>& a) {
  const uint32_t bits = a.exchange(0, std::memory_order_relaxed);
  float v;
  memcpy(&v, &bits, 4);
  return v;
}

std::string addrToString(const sockaddr_in& a) {
  char ip[INET_ADDRSTRLEN] = {};
  inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
  return std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
}

bool sameAddr(const sockaddr_in& a, const sockaddr_in& b) {
  return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

}  // namespace

TxEngine::TxEngine() = default;

TxEngine::~TxEngine() { stop(); }

bool TxEngine::init(const TxConfig& cfg, const CaptureFormat& fmt, std::string& err) {
  cfg_ = cfg;
  fmt_ = fmt;
  ch_ = static_cast<uint32_t>(cfg.sendChannels.size());
  if (ch_ < 1 || ch_ > kMaxChannels) {
    err = "send 1 (mono) or 2 (stereo) channels";
    return false;
  }
  for (int c : cfg.sendChannels)
    if (c < 0 || c >= fmt.channels) {
      err = "channel " + std::to_string(c + 1) + " does not exist (device has " + std::to_string(fmt.channels) + ")";
      return false;
    }
  if (cfg.returnChannel >= fmt.channels) {
    err = "return channel " + std::to_string(cfg.returnChannel + 1) + " does not exist";
    return false;
  }
  if (cfg.redundancy < 0 || cfg.redundancy > 3) {
    err = "redundancy must be 0..3";
    return false;
  }
  blockBytes_ = static_cast<size_t>(cfg.framesPerPacket) * ch_ * sizeof(int16_t);
  const size_t maxLen = sizeof(AudioHeader) + (cfg.redundancy + 1) * blockBytes_;
  if (cfg.framesPerPacket < 8 || maxLen > kMaxPacketBytes) {
    err = "packet would be " + std::to_string(maxLen) + " bytes; reduce --frames or --redundancy (max " +
          std::to_string(kMaxPacketBytes) + ")";
    return false;
  }
  pkt_.assign(maxLen, 0);
  newBlock_ = reinterpret_cast<int16_t*>(pkt_.data() + sizeof(AudioHeader) + cfg.redundancy * blockBytes_);

  std::random_device rd;
  streamId_ = rd() | 1u;
  click_ = makeChirp(fmt.sampleRate);
  clickInterval_ = static_cast<uint64_t>(cfg.clickIntervalSec * fmt.sampleRate);
  nextClick_ = fmt.sampleRate;  // first click after 1 s

  sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock_ == INVALID_SOCKET) {
    err = "socket() failed: " + std::to_string(WSAGetLastError());
    return false;
  }
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(INADDR_ANY);
  local.sin_port = htons(cfg.port);
  if (bind(sock_, reinterpret_cast<sockaddr*>(&local), sizeof local) == SOCKET_ERROR) {
    err = "cannot bind UDP port " + std::to_string(cfg.port) + " (already in use?) error " +
          std::to_string(WSAGetLastError());
    return false;
  }
  // Without this, an ICMP "port unreachable" from a closed receiver makes recvfrom fail.
  BOOL connReset = FALSE;
  DWORD ret = 0;
  WSAIoctl(sock_, SIO_UDP_CONNRESET, &connReset, sizeof connReset, nullptr, 0, &ret, nullptr, nullptr);
  u_long nonBlocking = 1;  // sendto must never block the audio thread
  ioctlsocket(sock_, FIONBIO, &nonBlocking);
  int sndbuf = 256 * 1024;
  setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof sndbuf);

  if (cfg.qos) {
    QOS_VERSION v{1, 0};
    if (!QOSCreateHandle(&v, &qos_)) qos_ = nullptr;
  }
  for (const sockaddr_in& a : cfg.staticClients) addClient(a, true);

  if (!cfg.csvPath.empty() && cfg.returnChannel >= 0) {
    csv_ = fopen(cfg.csvPath.c_str(), "w");
    if (csv_) fprintf(csv_, "index,click_frame,latency_ms,ncc\n");
  }
  return true;
}

void TxEngine::startThreads() {
  stop_ = false;
  control_ = std::thread(&TxEngine::controlMain, this);
  if (cfg_.returnChannel >= 0) analyzer_ = std::thread(&TxEngine::analyzerMain, this);
}

void TxEngine::stop() {
  if (sock_ != INVALID_SOCKET) {
    for (Client& c : clients_) {
      if (c.state.load() != 1) continue;
      ByePacket b{};
      b.h = makeHeader(PacketType::Bye, sizeof b);
      sendto(sock_, reinterpret_cast<const char*>(&b), sizeof b, 0, reinterpret_cast<const sockaddr*>(&c.addr),
             sizeof c.addr);
    }
  }
  stop_ = true;
  if (control_.joinable()) control_.join();
  if (analyzer_.joinable()) analyzer_.join();
  if (qos_) {
    QOSCloseHandle(qos_);
    qos_ = nullptr;
  }
  if (sock_ != INVALID_SOCKET) {
    closesocket(sock_);
    sock_ = INVALID_SOCKET;
  }
  if (csv_) {
    fclose(csv_);
    csv_ = nullptr;
  }
}

// ---------------------------------------------------------------------------------------
// Real-time path
// ---------------------------------------------------------------------------------------

void TxEngine::onCapture(const CaptureChunk& c) {
  const double sr = fmt_.sampleRate;
  const int64_t baseUs = c.qpcPosition100ns ? static_cast<int64_t>(c.qpcPosition100ns / 10)
                                            : nowUs() - static_cast<int64_t>(c.frames * 1e6 / sr);

  // Frames the driver dropped: keep the timeline continuous by sending silence for them.
  if (haveDevPos_ && c.devicePosition > expectedDevPos_) {
    const uint64_t gap = c.devicePosition - expectedDevPos_;
    gapFrames_.fetch_add(gap, std::memory_order_relaxed);
    pendingFlags_ |= kFlagDiscontinuity;
    const uint64_t pad = std::min<uint64_t>(gap, fmt_.sampleRate);
    for (uint64_t g = 0; g < pad; ++g)
      produceFrame(nullptr, baseUs - static_cast<int64_t>((pad - g) * 1e6 / sr));
  }
  const bool firstChunk = !haveDevPos_;
  haveDevPos_ = true;
  expectedDevPos_ = c.devicePosition + c.frames;
  if (c.discontinuity && !firstChunk) {  // drivers flag the very first buffer; not a glitch
    glitches_.fetch_add(1, std::memory_order_relaxed);
    pendingFlags_ |= kFlagDiscontinuity;
  }

  if (c.qpcPosition100ns) {
    const int64_t qpc = static_cast<int64_t>(c.qpcPosition100ns);
    const int64_t pos = static_cast<int64_t>(c.devicePosition);
    if (ppmBaseFrames_.load(std::memory_order_relaxed) < 0 && frames_.load(std::memory_order_relaxed) > 2 * sr) {
      ppmBaseQpc_.store(qpc, std::memory_order_relaxed);
      ppmBaseFrames_.store(pos, std::memory_order_relaxed);
    }
    ppmLastQpc_.store(qpc, std::memory_order_relaxed);
    ppmLastFrames_.store(pos, std::memory_order_relaxed);
  }

  const uint16_t bpf = fmt_.bytesPerFrame;
  for (uint32_t f = 0; f < c.frames; ++f)
    produceFrame(c.data ? c.data + static_cast<size_t>(f) * bpf : nullptr,
                 baseUs + static_cast<int64_t>(f * 1e6 / sr));
  frames_.fetch_add(c.frames, std::memory_order_relaxed);
}

void TxEngine::produceFrame(const uint8_t* frame, int64_t captureUs) {
  if (newFill_ == 0) blockCaptureUs_ = captureUs;

  float gen = 0.0f;
  const bool useGen = cfg_.source != SourceMode::Input;
  if (cfg_.source == SourceMode::Tone) {
    gen = 0.25f * static_cast<float>(std::sin(tonePhase_));
    tonePhase_ += kTwoPi * 440.0 / fmt_.sampleRate;
    if (tonePhase_ > kTwoPi) tonePhase_ -= kTwoPi;
  } else if (cfg_.source == SourceMode::Click) {
    if (frameCounter_ == nextClick_) {
      clickPos_ = 0;
      clickRing_.push(frameCounter_);
      nextClick_ += clickInterval_;
    }
    if (clickPos_ < click_.size()) gen = click_[clickPos_++];
  }

  int16_t* dst = newBlock_ + static_cast<size_t>(newFill_) * ch_;
  for (uint32_t k = 0; k < ch_; ++k) {
    int16_t s = 0;
    if (useGen)
      s = static_cast<int16_t>(lrintf(gen * 32767.0f));
    else if (frame)
      s = sampleToInt16(frame + static_cast<size_t>(cfg_.sendChannels[k]) * fmt_.bytesPerSample, fmt_.kind);
    dst[k] = s;
    const int a = s < 0 ? -static_cast<int>(s) : s;
    if (a >= 32767) clipped_.fetch_add(1, std::memory_order_relaxed);
    if (a > 0) atomicMaxFloat(peakBits_[k], a / 32768.0f);
  }
  if (cfg_.returnChannel >= 0) {
    const float r =
        frame ? sampleToFloat(frame + static_cast<size_t>(cfg_.returnChannel) * fmt_.bytesPerSample, fmt_.kind) : 0.0f;
    returnRing_.push(r);
    atomicMaxFloat(returnPeakBits_, std::fabs(r));
  }
  ++frameCounter_;
  if (++newFill_ == cfg_.framesPerPacket) sendPacket();
}

void TxEngine::sendPacket() {
  const int R = cfg_.redundancy;
  const size_t blocks = static_cast<size_t>(histBlocks_) + 1;
  uint8_t* payload = pkt_.data() + sizeof(AudioHeader) + static_cast<size_t>(R - histBlocks_) * blockBytes_;
  uint8_t* head = payload - sizeof(AudioHeader);
  const size_t len = sizeof(AudioHeader) + blocks * blockBytes_;

  AudioHeader h{};
  h.h = makeHeader(PacketType::Audio, len);
  h.seq = seq_++;
  h.streamId = streamId_;
  h.firstFrame = frameCounter_ - blocks * cfg_.framesPerPacket;
  h.captureTimeUs = static_cast<uint64_t>(blockCaptureUs_);
  h.sampleRate = fmt_.sampleRate;
  h.frameCount = static_cast<uint16_t>(blocks * cfg_.framesPerPacket);
  h.newFrames = static_cast<uint16_t>(cfg_.framesPerPacket);
  h.channels = static_cast<uint8_t>(ch_);
  h.format = static_cast<uint8_t>(SampleFormat::PcmS16LE);
  h.flags = pendingFlags_ | (cfg_.source != SourceMode::Input ? kFlagTestSignal : 0);
  const int64_t sendUs = nowUs();
  h.sendTimeUs = static_cast<uint64_t>(sendUs);
  memcpy(head, &h, sizeof h);

  for (Client& c : clients_) {
    if (c.state.load(std::memory_order_acquire) != 1) continue;
    const int r = sendto(sock_, reinterpret_cast<const char*>(head), static_cast<int>(len), 0,
                         reinterpret_cast<const sockaddr*>(&c.addr), sizeof c.addr);
    if (r == SOCKET_ERROR) {
      sendErrors_.fetch_add(1, std::memory_order_relaxed);
    } else {
      c.packets.fetch_add(1, std::memory_order_relaxed);
      packetsSent_.fetch_add(1, std::memory_order_relaxed);
    }
  }
  packetsBuilt_.fetch_add(1, std::memory_order_relaxed);
  captureAge_.add((sendUs - blockCaptureUs_) / 1000.0);

  if (R > 0) {
    uint8_t* block0 = pkt_.data() + sizeof(AudioHeader);
    memmove(block0, block0 + blockBytes_, static_cast<size_t>(R) * blockBytes_);
    if (histBlocks_ < R) ++histBlocks_;
  }
  newFill_ = 0;
  pendingFlags_ = 0;
}

// ---------------------------------------------------------------------------------------
// Clients (control thread)
// ---------------------------------------------------------------------------------------

TxEngine::Client* TxEngine::findClient(const sockaddr_in& a) {
  for (Client& c : clients_)
    if (c.state.load(std::memory_order_acquire) == 1 && sameAddr(c.addr, a)) return &c;
  return nullptr;
}

TxEngine::Client* TxEngine::addClient(const sockaddr_in& a, bool isStatic) {
  std::lock_guard<std::mutex> lock(clientsMutex_);
  if (Client* existing = findClient(a)) return existing;
  const int64_t now = nowUs();
  for (Client& c : clients_) {
    // A freed slot is not reused for 1 s so the audio thread never sees a half-written address.
    if (c.state.load() != 0 || (c.freedAtUs && now - c.freedAtUs < 1000000)) continue;
    c.addr = a;
    c.isStatic = isStatic;
    c.packets.store(0);
    c.lastHelloUs.store(isStatic ? 0 : now);
    {
      std::lock_guard<std::mutex> l2(c.m);
      c.hasStats = false;
      c.name.clear();
    }
    c.qosFlow = 0;
    if (qos_) {
      QOS_FLOWID flow = 0;
      if (QOSAddSocketToFlow(qos_, sock_, reinterpret_cast<sockaddr*>(&c.addr), QOSTrafficTypeVoice,
                             QOS_NON_ADAPTIVE_FLOW, &flow)) {
        c.qosFlow = flow;
        qosFlows_.fetch_add(1);
      } else {
        qosFailures_.fetch_add(1);
      }
    }
    c.state.store(1, std::memory_order_release);
    return &c;
  }
  return nullptr;  // all slots in use
}

void TxEngine::removeClient(Client* c) {
  std::lock_guard<std::mutex> lock(clientsMutex_);
  if (c->state.load() != 1) return;
  c->state.store(0, std::memory_order_release);
  c->freedAtUs = nowUs();
  if (qos_ && c->qosFlow) {
    QOSRemoveSocketFromFlow(qos_, sock_, c->qosFlow, 0);
    c->qosFlow = 0;
    qosFlows_.fetch_sub(1);
  }
}

void TxEngine::controlMain() {
  uint8_t buf[2048];
  while (!stop_.load()) {
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(sock_, &rs);
    timeval tv{0, 100000};
    const int ready = select(0, &rs, nullptr, nullptr, &tv);
    const int64_t now = nowUs();
    if (ready > 0) {
      for (;;) {
        sockaddr_in from{};
        int fromLen = sizeof from;
        const int n = recvfrom(sock_, reinterpret_cast<char*>(buf), sizeof buf, 0, reinterpret_cast<sockaddr*>(&from),
                               &fromLen);
        if (n <= 0) break;
        const int64_t recvUs = nowUs();
        const uint8_t type = peekType(buf, static_cast<size_t>(n));
        if (type == static_cast<uint8_t>(PacketType::Hello) && n == static_cast<int>(sizeof(HelloPacket))) {
          HelloPacket hp;
          memcpy(&hp, buf, sizeof hp);
          hp.name[sizeof hp.name - 1] = '\0';
          Client* c = findClient(from);
          if (!c) c = addClient(from, false);
          if (c) {
            c->lastHelloUs.store(recvUs);
            std::lock_guard<std::mutex> l(c->m);
            c->stats = hp;
            c->hasStats = true;
            c->name = hp.name;
          }
          HelloAckPacket ack{};
          ack.h = makeHeader(PacketType::HelloAck, sizeof ack);
          ack.clientId = hp.clientId;
          ack.echoClientTimeUs = hp.clientTimeUs;
          ack.serverRecvTimeUs = static_cast<uint64_t>(recvUs);
          ack.streamId = streamId_;
          ack.sampleRate = fmt_.sampleRate;
          ack.channels = static_cast<uint8_t>(ch_);
          copyName(ack.serverName, cfg_.serverName.c_str());
          ack.serverSendTimeUs = static_cast<uint64_t>(nowUs());
          sendto(sock_, reinterpret_cast<const char*>(&ack), sizeof ack, 0, reinterpret_cast<const sockaddr*>(&from),
                 sizeof from);
        } else if (type == static_cast<uint8_t>(PacketType::Bye)) {
          Client* c = findClient(from);
          if (c && !c->isStatic) removeClient(c);
        } else if (type == static_cast<uint8_t>(PacketType::Discover) && n == static_cast<int>(sizeof(DiscoverPacket))) {
          DiscoverPacket dp;
          memcpy(&dp, buf, sizeof dp);
          AnnouncePacket an{};
          an.h = makeHeader(PacketType::Announce, sizeof an);
          an.nonce = dp.nonce;
          an.streamId = streamId_;
          an.sampleRate = fmt_.sampleRate;
          an.serverPort = cfg_.port;
          an.framesPerPacket = static_cast<uint16_t>(cfg_.framesPerPacket);
          an.channels = static_cast<uint8_t>(ch_);
          an.redundancy = static_cast<uint8_t>(cfg_.redundancy);
          int active = 0;
          for (const Client& c : clients_) active += c.state.load() == 1 ? 1 : 0;
          an.clientCount = static_cast<uint8_t>(active);
          an.flags = static_cast<uint8_t>((cfg_.source != SourceMode::Input ? 1 : 0) | (cfg_.returnChannel >= 0 ? 2 : 0));
          copyName(an.serverName, cfg_.serverName.c_str());
          sendto(sock_, reinterpret_cast<const char*>(&an), sizeof an, 0, reinterpret_cast<const sockaddr*>(&from),
                 sizeof from);
          discoverReplies_.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
    for (Client& c : clients_) {
      if (c.state.load() != 1 || c.isStatic) continue;
      if (now - c.lastHelloUs.load() > kClientTimeoutMs * 1000LL) removeClient(&c);
    }
  }
}

// ---------------------------------------------------------------------------------------
// Loopback latency measurement (analyzer thread)
// ---------------------------------------------------------------------------------------

void TxEngine::analyzerMain() {
  const double sr = fmt_.sampleRate;
  const size_t kHist = 1u << 19;  // ~10.9 s at 48 kHz
  const size_t mask = kHist - 1;
  std::vector<float> hist(kHist, 0.0f);
  std::vector<float> tmp(4096);
  std::vector<float> seg;
  std::deque<uint64_t> pending;
  uint64_t have = 0;
  size_t index = 0;
  const size_t searchLen =
      static_cast<size_t>(std::min(0.45 * sr, static_cast<double>(clickInterval_ - click_.size() - 1)));

  while (!stop_.load()) {
    const size_t n = returnRing_.read(tmp.data(), tmp.size());
    for (size_t i = 0; i < n; ++i) hist[(have + i) & mask] = tmp[i];
    have += n;
    uint64_t cf;
    while (clickRing_.pop(cf)) pending.push_back(cf);

    while (!pending.empty() && have >= pending.front() + searchLen + click_.size()) {
      const uint64_t c0 = pending.front();
      pending.pop_front();
      if (have - c0 > kHist - 4096) {
        std::lock_guard<std::mutex> l(measureMutex_);
        ++misses_;
        continue;
      }
      seg.resize(searchLen + click_.size());
      for (size_t j = 0; j < seg.size(); ++j) seg[j] = hist[(c0 + j) & mask];
      const MatchResult m = findTemplate(seg.data(), seg.size(), click_.data(), click_.size(), 0.4);
      std::lock_guard<std::mutex> l(measureMutex_);
      lastNcc_ = m.ncc;
      if (m.ok) {
        const double ms = m.lagFrames * 1000.0 / sr;
        measured_.push_back(ms);
        lastMs_ = ms;
        if (csv_) {
          fprintf(csv_, "%zu,%llu,%.4f,%.3f\n", index, static_cast<unsigned long long>(c0), ms, m.ncc);
          fflush(csv_);
        }
      } else {
        ++misses_;
      }
      ++index;
    }
    if (n == 0) Sleep(5);
  }
}

// ---------------------------------------------------------------------------------------
// Console accessors
// ---------------------------------------------------------------------------------------

float TxEngine::takePeak(int ch) { return ch < kMaxChannels ? takeFloat(peakBits_[ch]) : 0.0f; }

float TxEngine::takeReturnPeak() { return takeFloat(returnPeakBits_); }

double TxEngine::deviceClockPpm() const {
  const int64_t bf = ppmBaseFrames_.load();
  if (bf < 0) return 0;
  const double frames = static_cast<double>(ppmLastFrames_.load() - bf);
  const double secs = (ppmLastQpc_.load() - ppmBaseQpc_.load()) / 1e7;
  if (secs < 5.0) return 0;
  return (frames / fmt_.sampleRate / secs - 1.0) * 1e6;
}

std::vector<ClientView> TxEngine::clients() {
  std::vector<ClientView> out;
  const int64_t now = nowUs();
  for (Client& c : clients_) {
    if (c.state.load() != 1) continue;
    ClientView v;
    v.address = addrToString(c.addr);
    v.isStatic = c.isStatic;
    v.packetsSent = c.packets.load();
    const int64_t lh = c.lastHelloUs.load();
    v.secondsSinceHello = lh ? (now - lh) / 1e6 : -1;
    {
      std::lock_guard<std::mutex> l(c.m);
      v.name = c.name;
      v.hasStats = c.hasStats;
      v.stats = c.stats;
    }
    out.push_back(v);
  }
  return out;
}

MeasureView TxEngine::measurement() {
  std::lock_guard<std::mutex> l(measureMutex_);
  MeasureView v;
  v.stats = computeStats(measured_);
  v.misses = misses_;
  v.lastMs = lastMs_;
  v.lastNcc = lastNcc_;
  v.any = !measured_.empty();
  return v;
}

std::vector<double> TxEngine::measurementValues() {
  std::lock_guard<std::mutex> l(measureMutex_);
  return measured_;
}

std::string TxEngine::qosStatus() const {
  if (!cfg_.qos) return "off";
  if (!qos_) return "unavailable";
  return std::to_string(qosFlows_.load()) + " voice flow(s)" +
         (qosFailures_.load() ? ", " + std::to_string(qosFailures_.load()) + " failed" : "");
}

}  // namespace vmon
