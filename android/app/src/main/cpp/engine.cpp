#include "engine.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <oboe/OboeExtensions.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>

#define LOG_TAG "VMonitor"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace vmon {

namespace {

int64_t monoNs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
int64_t monoUs() { return monoNs() / 1000; }

constexpr int64_t kLossTimeoutNs = 200LL * 1000 * 1000;  // no packets for 200 ms = signal lost
bool resolveHost(const std::string& host, int port, sockaddr_in& out) {
  out = {};
  out.sin_family = AF_INET;
  out.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1) return true;
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
  out.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
  freeaddrinfo(res);
  return true;
}

}  // namespace

Engine::Engine() {
  std::random_device rd;
  clientId_ = rd();
}

Engine::~Engine() { stop(); }

void Engine::setVolumeDb(float db) {
  if (db < -60.0f) db = -60.0f;
  if (db > 12.0f) db = 12.0f;
  volLin_.store(std::pow(10.0f, db / 20.0f));
}

void Engine::setError(const std::string& e) {
  std::lock_guard<std::mutex> l(errMutex_);
  lastError_ = e;
  LOGW("%s", e.c_str());
}

std::string Engine::lastError() {
  std::lock_guard<std::mutex> l(errMutex_);
  return lastError_;
}

bool Engine::start(const std::string& host, int port, int localPort, const std::string& name) {
  stop();
  host_ = host;
  port_ = port;
  localPort_ = localPort;
  name_ = name;
  {
    std::lock_guard<std::mutex> l(errMutex_);
    lastError_.clear();
  }
  packetsRx_ = packetsLost_ = packetsLate_ = recovered_ = duplicates_ = 0;
  playout_.underruns = playout_.concealed = playout_.signalLosses = playout_.skips = 0;
  restarts_ = 0;
  clearGauges();
  arrGapCur_ = kGapCur_ = 0;
  lastKernelUs_ = arrWinStartUs_ = 0;
  haveSeq_ = havePrevTransit_ = everPlayed_ = false;
  jitterUs_ = 0;
  lastAudioUs_ = lastAckUs_ = 0;
  curStreamId_ = 0;
  transit_.reset();
  capToArrival_.reset();
  sync_.reset();
  lastArrivalNs_.store(0);
  running_ = true;
  state_ = kConnecting;
  {
    std::lock_guard<std::mutex> l(streamMutex_);
    if (!openStream()) {
      state_ = kError;
      running_ = false;
      return false;
    }
  }
  net_ = std::thread(&Engine::netMain, this);
  return true;
}

void Engine::stop() {
  running_ = false;
  if (net_.joinable()) net_.join();
  std::lock_guard<std::mutex> l(streamMutex_);
  closeStream();
  state_ = kStopped;
  clearGauges();  // counters stay readable as the session summary; live gauges do not
}

void Engine::clearGauges() {
  for (auto* g : {&playout_.jitterBufferMs, &playout_.headroomMs, &playout_.driftPpm, &playout_.ratioPpm,
                  &playout_.peakL, &playout_.peakR, &playout_.limiterDb, &cbGapWin_, &arrGapWin_})
    g->store(0.0f);
  cbFramesWin_ = 0;
  netP50_ = netP95_ = netP99_ = capP50_ = jitterMs_ = 0.0;
}

// ---------------------------------------------------------------------------------------
// Oboe stream
// ---------------------------------------------------------------------------------------

bool Engine::openStream() {
  oboe::AudioStreamBuilder b;
  b.setDirection(oboe::Direction::Output)
      ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
      ->setSharingMode(oboe::SharingMode::Exclusive)
      ->setFormat(oboe::AudioFormat::Float)
      ->setChannelCount(oboe::ChannelCount::Stereo)
      ->setUsage(oboe::Usage::Media)
      ->setContentType(oboe::ContentType::Music)
      ->setDataCallback(this)
      ->setErrorCallback(this);
  // No setSampleRate(): the stream opens at the device's native rate, so Android inserts no
  // resampler. The only rate conversion is ours (48 kHz -> native, plus drift trim).
  std::shared_ptr<oboe::AudioStream> s;
  oboe::Result r = b.openStream(s);
  if (r != oboe::Result::OK || !s) {
    setError(std::string("Cannot open audio output: ") + oboe::convertToText(r));
    return false;
  }
  const int32_t rate = s->getSampleRate();
  outRate_.store(rate);
  playout_.setOutputRate(rate);  // callback is not running yet
  const int32_t burst = s->getFramesPerBurst();
  s->setBufferSizeInFrames(burst * 2);
  tuner_ = std::make_unique<oboe::LatencyTuner>(*s);
  seenGen_ = 0xFFFFFFFFu;  // re-derive rates on the first callback
  r = s->requestStart();
  if (r != oboe::Result::OK) {
    setError(std::string("Cannot start audio output: ") + oboe::convertToText(r));
    s->close();
    tuner_.reset();
    return false;
  }
  stream_ = s;
  LOGI("output: %d Hz, burst %d, buffer %d, %s, %s, mmap %d, device %d", rate, burst, s->getBufferSizeInFrames(),
       s->getSharingMode() == oboe::SharingMode::Exclusive ? "exclusive" : "shared",
       s->getAudioApi() == oboe::AudioApi::AAudio ? "AAudio" : "OpenSL ES", oboe::OboeExtensions::isMMapUsed(s.get()),
       s->getDeviceId());
  return true;
}

void Engine::closeStream() {
  if (stream_) {
    stream_->stop();
    stream_->close();
    stream_.reset();
  }
  tuner_.reset();
}

void Engine::onErrorAfterClose(oboe::AudioStream*, oboe::Result error) {
  // Typically ErrorDisconnected: headphones unplugged/plugged or route change. Reopen on the
  // new default device. (Kotlin mutes on "audio becoming noisy" for hearing safety.)
  LOGW("stream closed: %s", oboe::convertToText(error));
  if (!running_.load()) return;
  restarts_.fetch_add(1);
  std::lock_guard<std::mutex> l(streamMutex_);
  stream_.reset();
  tuner_.reset();
  if (!openStream()) state_ = kError;
}

// ---------------------------------------------------------------------------------------
// Audio callback (all playout logic lives in Playout)
// ---------------------------------------------------------------------------------------

oboe::DataCallbackResult Engine::onAudioReady(oboe::AudioStream* s, void* audioData, int32_t n) {
  if (tuner_) tuner_->tune();
  {  // timing diagnostics (relaxed atomics only)
    const int64_t t = monoNs();
    if (lastCbNs_ > 0) cbGapCur_ = std::max(cbGapCur_, static_cast<float>((t - lastCbNs_) / 1e6));
    lastCbNs_ = t;
    cbFramesCur_ = std::max(cbFramesCur_, n);
    if (t - cbWinStartNs_ >= 2000000000LL) {
      cbGapWin_.store(cbGapCur_, std::memory_order_relaxed);
      cbFramesWin_.store(cbFramesCur_, std::memory_order_relaxed);
      cbGapCur_ = 0;
      cbFramesCur_ = 0;
      cbWinStartNs_ = t;
    }
  }
  const uint32_t gen = streamGen_.load(std::memory_order_acquire);
  if (gen != seenGen_) {
    seenGen_ = gen;
    playout_.resetStream(txRate_.load(std::memory_order_relaxed));
  }
  const int64_t lastArr = lastArrivalNs_.load(std::memory_order_relaxed);
  const bool flowing = lastArr > 0 && monoNs() - lastArr < kLossTimeoutNs;
  const float gain = muted_.load(std::memory_order_relaxed) ? 0.0f : volLin_.load(std::memory_order_relaxed);
  playout_.render(jb_, flowing, mode_.load(std::memory_order_relaxed), gain, static_cast<float*>(audioData), n,
                  s->getChannelCount());
  return oboe::DataCallbackResult::Continue;
}

// ---------------------------------------------------------------------------------------
// Network thread
// ---------------------------------------------------------------------------------------

void Engine::sendHello(int fd, const sockaddr_in& srv) {
  HelloPacket h{};
  h.h = makeHeader(PacketType::Hello, sizeof h);
  h.clientId = clientId_;
  copyName(h.name, name_.c_str());
  h.packetsReceived = static_cast<uint32_t>(packetsRx_.load());
  h.packetsLost = static_cast<uint32_t>(packetsLost_.load());
  h.packetsLate = static_cast<uint32_t>(packetsLate_.load());
  h.underruns = static_cast<uint32_t>(playout_.underruns.load());
  h.concealedFrames = static_cast<uint32_t>(playout_.concealed.load());
  {
    // xruns need the stream; avoid blocking if a reopen holds the lock
    std::unique_lock<std::mutex> l(streamMutex_, std::try_to_lock);
    if (l.owns_lock() && stream_) {
      auto x = stream_->getXRunCount();
      h.xruns = x ? static_cast<uint32_t>(x.value()) : 0;
      auto lat = stream_->calculateLatencyMillis();
      h.outputLatencyMs = lat ? static_cast<float>(lat.value()) : -1.0f;
    } else {
      h.outputLatencyMs = -1.0f;
    }
  }
  h.jitterBufferMs = playout_.jitterBufferMs.load();
  h.networkJitterMs = static_cast<float>(jitterMs_.load());
  h.driftPpm = playout_.driftPpm.load();
  h.rttMs = static_cast<float>(sync_.minRttUs() / 1000.0);
  h.transitMedianMs = static_cast<float>(netP50_.load());
  h.outputSampleRate = static_cast<uint32_t>(outRate_.load());
  h.outputRoute = static_cast<uint8_t>(route_.load());
  h.muted = muted_.load() ? 1 : 0;
  h.state = static_cast<uint8_t>(state_.load());
  h.clientTimeUs = static_cast<uint64_t>(monoUs());
  sendto(fd, &h, sizeof h, 0, reinterpret_cast<const sockaddr*>(&srv), sizeof srv);
}

void Engine::handleAudio(const uint8_t* buf, size_t n, int64_t arrivalUs) {
  AudioHeader h;
  std::memcpy(&h, buf, sizeof h);
  if (h.channels < 1 || h.channels > kMaxChannels || h.format != static_cast<uint8_t>(SampleFormat::PcmS16LE) ||
      h.sampleRate < 8000 || h.sampleRate > 192000 || h.newFrames > h.frameCount ||
      n != sizeof h + static_cast<size_t>(h.frameCount) * h.channels * 2)
    return;

  const int64_t newest = jb_.newestEnd();
  int64_t localFirst = static_cast<int64_t>(h.firstFrame) + offset_;
  const bool newStream = h.streamId != curStreamId_ || h.sampleRate != txRate_.load() ||
                         h.channels != txChannels_.load();
  const bool jumped = !newStream && (localFirst > newest + JitterBuffer::kCapacity / 2 ||
                                     localFirst + h.frameCount < newest - JitterBuffer::kCapacity / 2);
  if (newStream || jumped) {
    // Map the new timeline far beyond anything stored so stale stamps can never match.
    offset_ = newest + 2 * JitterBuffer::kCapacity - static_cast<int64_t>(h.firstFrame);
    localFirst = static_cast<int64_t>(h.firstFrame) + offset_;
    curStreamId_ = h.streamId;
    txRate_.store(h.sampleRate);
    txChannels_.store(h.channels);
    haveSeq_ = false;
    havePrevTransit_ = false;
    streamGen_.fetch_add(1, std::memory_order_release);
    LOGI("stream %08X: %u Hz, %u ch, %u frames/packet", h.streamId, h.sampleRate, h.channels, h.newFrames);
  }
  framesPerPacket_.store(h.newFrames);
  redundancy_.store(h.newFrames ? h.frameCount / h.newFrames - 1 : 0);

  packetsRx_.fetch_add(1, std::memory_order_relaxed);
  if (!haveSeq_) {
    expectedSeq_ = h.seq + 1;
    haveSeq_ = true;
  } else if (h.seq == expectedSeq_) {
    ++expectedSeq_;
  } else if (static_cast<int32_t>(h.seq - expectedSeq_) > 0) {
    packetsLost_.fetch_add(h.seq - expectedSeq_, std::memory_order_relaxed);
    expectedSeq_ = h.seq + 1;
  } else if (packetsLost_.load() > 0) {
    packetsLost_.fetch_sub(1, std::memory_order_relaxed);  // reordered, not lost
  }

  int64_t floor = playout_.readFloor();
  if (floor < 0) floor = std::max<int64_t>(0, jb_.newestEnd() - JitterBuffer::kCapacity / 2);
  const int64_t newStart = localFirst + h.frameCount - h.newFrames;
  const auto* pcm = reinterpret_cast<const int16_t*>(buf + sizeof h);
  const JitterBuffer::WriteResult wr = jb_.write(localFirst, pcm, h.frameCount, h.channels, floor, newStart);
  if (newStart + h.newFrames <= floor) packetsLate_.fetch_add(1, std::memory_order_relaxed);
  if (wr.storedBefore) recovered_.fetch_add(wr.storedBefore, std::memory_order_relaxed);
  if (wr.duplicate) duplicates_.fetch_add(wr.duplicate, std::memory_order_relaxed);
  if (lastAudioUs_ > 0) arrGapCur_ = std::max(arrGapCur_, static_cast<float>((arrivalUs - lastAudioUs_) / 1000.0));
  if (arrivalUs - arrWinStartUs_ >= 2000000) {
    arrGapWin_.store(arrGapCur_, std::memory_order_relaxed);
    LOGI("timing 2s: packet max gap %.2f ms (kernel %.2f) | callback max gap %.2f ms, max %d frames | jb %.2f ms, headroom %.2f ms, "
         "underruns %llu",
         arrGapCur_, kGapCur_, cbGapWin_.load(std::memory_order_relaxed), cbFramesWin_.load(std::memory_order_relaxed),
         playout_.jitterBufferMs.load(), playout_.headroomMs.load(), (unsigned long long)playout_.underruns.load());
    arrGapCur_ = 0;
    kGapCur_ = 0;
    arrWinStartUs_ = arrivalUs;
  }
  lastArrivalNs_.store(arrivalUs * 1000, std::memory_order_relaxed);
  lastAudioUs_ = arrivalUs;

  const int64_t tr = arrivalUs - static_cast<int64_t>(h.sendTimeUs);
  if (havePrevTransit_) jitterUs_ += (std::fabs(static_cast<double>(tr - prevTransitUs_)) - jitterUs_) / 16.0;
  prevTransitUs_ = tr;
  havePrevTransit_ = true;
  jitterMs_.store(jitterUs_ / 1000.0, std::memory_order_relaxed);
  if (sync_.valid()) {
    transit_.add((arrivalUs + sync_.offsetUs() - static_cast<int64_t>(h.sendTimeUs)) / 1000.0);
    capToArrival_.add((arrivalUs + sync_.offsetUs() - static_cast<int64_t>(h.captureTimeUs)) / 1000.0);
  }
}

void Engine::netMain() {
  // Best effort: URGENT_AUDIO-like priority for the receive thread.
  int gotPrio = 0;
  for (int prio : {-19, -16, -10})
    if (setpriority(PRIO_PROCESS, 0, prio) == 0) {
      gotPrio = prio;
      break;
    }
  LOGI("network thread nice %d", gotPrio);

  int fd = -1;
  sockaddr_in srv{};
  bool haveSrv = false;
  int64_t lastHello = 0, lastSockTry = 0, lastResolve = 0, lastStats = monoUs();
  uint8_t buf[2048];

  while (running_.load()) {
    const int64_t now = monoUs();
    if (fd < 0 && now - lastSockTry > 1000000) {
      lastSockTry = now;
      fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      if (fd >= 0) {
        int rcv = 256 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
        int one = 1;  // kernel receive timestamps (diagnostics: link batching vs thread scheduling)
        setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one);
        int tos = 0xB8;  // DSCP EF for the keep-alives
        setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons(static_cast<uint16_t>(localPort_));
        if (bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof local) != 0) {
          local.sin_port = 0;  // port busy: any port works because the transmitter replies to the source
          bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof local);
        }
      } else {
        setError(std::string("socket: ") + strerror(errno));
      }
    }
    if (!haveSrv && now - lastResolve > 2000000) {
      lastResolve = now;
      haveSrv = resolveHost(host_, port_, srv);
      if (!haveSrv) setError("Cannot resolve " + host_);
    }
    if (fd >= 0 && haveSrv && now - lastHello >= kHelloIntervalMs * 1000LL) {
      lastHello = now;
      sendHello(fd, srv);
    }

    if (fd >= 0) {
      pollfd p{fd, POLLIN, 0};
      const int pr = poll(&p, 1, 10);
      if (pr > 0 && (p.revents & POLLIN)) {
        for (;;) {
          sockaddr_in from{};
          iovec iov{buf, sizeof buf};
          alignas(cmsghdr) char ctrl[64];
          msghdr msg{};
          msg.msg_name = &from;
          msg.msg_namelen = sizeof from;
          msg.msg_iov = &iov;
          msg.msg_iovlen = 1;
          msg.msg_control = ctrl;
          msg.msg_controllen = sizeof ctrl;
          const ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT);
          if (n <= 0) break;
          const int64_t arr = monoUs();
          for (cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SO_TIMESTAMPNS) {
              timespec ts;
              std::memcpy(&ts, CMSG_DATA(cm), sizeof ts);
              const int64_t k = static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;  // CLOCK_REALTIME
              if (lastKernelUs_ > 0) kGapCur_ = std::max(kGapCur_, static_cast<float>((k - lastKernelUs_) / 1000.0));
              lastKernelUs_ = k;
            }
          }
          if (!haveSrv || from.sin_addr.s_addr != srv.sin_addr.s_addr) continue;  // only our transmitter
          const uint8_t type = peekType(buf, static_cast<size_t>(n));
          if (type == static_cast<uint8_t>(PacketType::Audio) && n >= static_cast<ssize_t>(sizeof(AudioHeader))) {
            handleAudio(buf, static_cast<size_t>(n), arr);
          } else if (type == static_cast<uint8_t>(PacketType::HelloAck) &&
                     n == static_cast<ssize_t>(sizeof(HelloAckPacket))) {
            HelloAckPacket a;
            std::memcpy(&a, buf, sizeof a);
            if (a.clientId == clientId_) {
              sync_.add(static_cast<int64_t>(a.echoClientTimeUs), static_cast<int64_t>(a.serverRecvTimeUs),
                        static_cast<int64_t>(a.serverSendTimeUs), arr);
              lastAckUs_ = arr;
            }
          }
        }
      } else if (pr < 0 && errno != EINTR) {
        close(fd);
        fd = -1;
      }
    } else {
      usleep(20000);
    }

    // Connection state for the UI.
    const int64_t t = monoUs();
    int st;
    if (state_.load() == kError) st = kError;
    else if (lastAudioUs_ && t - lastAudioUs_ < 300000) st = kPlaying, everPlayed_ = true;
    else if (everPlayed_) st = kSignalLost;
    else if (lastAckUs_ && t - lastAckUs_ < 2000000) st = kWaiting;
    else st = kConnecting;
    state_.store(st);

    if (t - lastStats >= 2000000) {
      lastStats = t;
      const Percentiles p = transit_.rotate();
      const Percentiles c = capToArrival_.rotate();
      if (p.count) {
        netP50_.store(p.median);
        netP95_.store(p.p95);
        netP99_.store(p.p99);
      }
      if (c.count) capP50_.store(c.median);
    }
  }

  if (fd >= 0) {
    if (haveSrv) {
      ByePacket b{};
      b.h = makeHeader(PacketType::Bye, sizeof b);
      b.clientId = clientId_;
      sendto(fd, &b, sizeof b, 0, reinterpret_cast<const sockaddr*>(&srv), sizeof srv);
    }
    close(fd);
  }
}

// ---------------------------------------------------------------------------------------
// Statistics (UI thread)
// ---------------------------------------------------------------------------------------

void Engine::getStats(double* o, int n) {
  double v[kStCount] = {};
  v[kStState] = state_.load();
  v[kStPacketsRx] = static_cast<double>(packetsRx_.load());
  v[kStPacketsLost] = static_cast<double>(packetsLost_.load());
  v[kStPacketsLate] = static_cast<double>(packetsLate_.load());
  v[kStRecoveredFrames] = static_cast<double>(recovered_.load());
  v[kStUnderruns] = static_cast<double>(playout_.underruns.load());
  v[kStConcealedFrames] = static_cast<double>(playout_.concealed.load());
  v[kStJitterBufferMs] = playout_.jitterBufferMs.load();
  v[kStHeadroomMs] = playout_.headroomMs.load();
  v[kStOutputLatencyMs] = -1;
  v[kStTxRate] = txRate_.load();
  v[kStTxChannels] = txChannels_.load();
  v[kStFramesPerPacket] = framesPerPacket_.load();
  v[kStRttMs] = sync_.valid() ? sync_.minRttUs() / 1000.0 : -1;
  v[kStNetP50] = netP50_.load();
  v[kStNetP95] = netP95_.load();
  v[kStNetP99] = netP99_.load();
  v[kStJitterMs] = jitterMs_.load();
  v[kStDriftPpm] = playout_.driftPpm.load();
  v[kStPeakL] = playout_.peakL.exchange(0.0f);
  v[kStPeakR] = playout_.peakR.exchange(0.0f);
  v[kStLimiterDb] = playout_.limiterDb.exchange(0.0f);
  v[kStRestarts] = static_cast<double>(restarts_.load());
  v[kStCaptureToArrivalP50] = capP50_.load();
  v[kStSignalLosses] = static_cast<double>(playout_.signalLosses.load());
  v[kStLatencyMode] = mode_.load();
  v[kStDuplicates] = static_cast<double>(duplicates_.load());
  v[kStRatioPpm] = playout_.ratioPpm.load();
  v[kStSkips] = static_cast<double>(playout_.skips.load());
  v[kStRedundancy] = redundancy_.load();
  v[kStCbFramesMax] = cbFramesWin_.load();
  v[kStCbGapMaxMs] = cbGapWin_.load();
  v[kStArrivalGapMaxMs] = arrGapWin_.load();
  {
    std::lock_guard<std::mutex> l(streamMutex_);
    if (stream_) {
      const int32_t rate = stream_->getSampleRate();
      auto x = stream_->getXRunCount();
      v[kStXruns] = x ? x.value() : 0;
      auto lat = stream_->calculateLatencyMillis();
      v[kStOutputLatencyMs] = lat ? lat.value() : -1;
      v[kStOutputBufferMs] = 1000.0 * stream_->getBufferSizeInFrames() / rate;
      v[kStBurstFrames] = stream_->getFramesPerBurst();
      v[kStOutputRate] = rate;
      v[kStMmap] = oboe::OboeExtensions::isMMapUsed(stream_.get()) ? 1 : 0;
      v[kStExclusive] = stream_->getSharingMode() == oboe::SharingMode::Exclusive ? 1 : 0;
      v[kStAudioApi] = stream_->getAudioApi() == oboe::AudioApi::AAudio ? 1 : 2;
      v[kStDeviceId] = stream_->getDeviceId();
    }
  }
  for (int i = 0; i < n && i < kStCount; ++i) o[i] = v[i];
}

}  // namespace vmon
