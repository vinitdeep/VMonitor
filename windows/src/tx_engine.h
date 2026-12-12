// Transmitter engine: packetizes captured audio and sends it by UDP to every registered
// receiver. onCapture() runs on the WASAPI real-time thread and never allocates, locks or
// prints. A control thread handles Hello/Bye from receivers; an optional analyzer thread
// measures end-to-end latency from a physical loopback (see docs/LATENCY_TESTING.md).
#pragma once

#include "win_util.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "latency_analyzer.h"
#include "latency_histogram.h"
#include "spsc_ring.h"
#include "vmon_protocol.h"
#include "wasapi_capture.h"

namespace vmon {

enum class SourceMode { Input, Tone, Click };

struct TxConfig {
  std::vector<int> sendChannels{0};  // capture channel indices (0-based): 1 = mono, 2 = stereo
  int returnChannel = -1;            // capture channel carrying the phone's output (measure mode)
  uint32_t framesPerPacket = 64;
  int redundancy = 0;                // previous blocks repeated in every packet (0..3)
  uint16_t port = kDefaultServerPort;
  std::vector<sockaddr_in> staticClients;
  SourceMode source = SourceMode::Input;
  double clickIntervalSec = 0.5;
  std::string csvPath;
  std::string serverName = "V Monitor TX";
  bool qos = true;
};

struct ClientView {
  std::string address;
  std::string name;
  bool isStatic = false;
  bool hasStats = false;
  double secondsSinceHello = 0;
  uint64_t packetsSent = 0;
  HelloPacket stats{};
};

struct MeasureView {
  LatencyStats stats;
  size_t misses = 0;
  double lastMs = 0;
  double lastNcc = 0;
  bool any = false;
};

class TxEngine {
 public:
  static constexpr int kMaxClients = 16;

  TxEngine();
  ~TxEngine();

  bool init(const TxConfig& cfg, const CaptureFormat& fmt, std::string& err);
  void startThreads();
  void stop();  // sends Bye to clients and joins threads

  void onCapture(const CaptureChunk& c);  // real-time thread

  // ---- statistics for the console (any thread) ----
  uint64_t packetsBuilt() const { return packetsBuilt_.load(std::memory_order_relaxed); }
  uint64_t packetsSent() const { return packetsSent_.load(std::memory_order_relaxed); }
  uint64_t sendErrors() const { return sendErrors_.load(std::memory_order_relaxed); }
  uint64_t glitches() const { return glitches_.load(std::memory_order_relaxed); }
  uint64_t gapFrames() const { return gapFrames_.load(std::memory_order_relaxed); }
  uint64_t clipped() const { return clipped_.load(std::memory_order_relaxed); }
  uint64_t framesCaptured() const { return frames_.load(std::memory_order_relaxed); }
  uint64_t discoverReplies() const { return discoverReplies_.load(std::memory_order_relaxed); }
  float takePeak(int ch);  // peak since last call, linear 0..1
  float takeReturnPeak();
  Percentiles captureAgeWindow() { return captureAge_.rotate(); }
  Percentiles captureAgeTotal() const { return captureAge_.total(); }
  double deviceClockPpm() const;  // capture clock vs QPC (exclusive mode, after warm-up)
  std::vector<ClientView> clients();
  MeasureView measurement();
  bool measuring() const { return cfg_.returnChannel >= 0; }
  uint32_t streamId() const { return streamId_; }
  std::string qosStatus() const;
  std::vector<double> measurementValues();

 private:
  struct Client {
    std::atomic<int> state{0};  // 0 free, 1 active
    sockaddr_in addr{};
    bool isStatic = false;
    int64_t freedAtUs = 0;
    std::atomic<int64_t> lastHelloUs{0};
    std::atomic<uint64_t> packets{0};
    uint32_t qosFlow = 0;
    std::mutex m;  // guards the fields below (non-RT threads only)
    HelloPacket stats{};
    bool hasStats = false;
    std::string name;
  };

  void produceFrame(const uint8_t* frame, int64_t captureUs);
  void sendPacket();
  void controlMain();
  void analyzerMain();
  Client* findClient(const sockaddr_in& a);
  Client* addClient(const sockaddr_in& a, bool isStatic);
  void removeClient(Client* c);

  TxConfig cfg_;
  CaptureFormat fmt_;
  SOCKET sock_ = INVALID_SOCKET;
  HANDLE qos_ = nullptr;
  std::atomic<int> qosFlows_{0};
  std::atomic<int> qosFailures_{0};

  // packet assembly: [AudioHeader slot][block 0]...[block R]; block R holds the new frames
  std::vector<uint8_t> pkt_;
  size_t blockBytes_ = 0;
  int16_t* newBlock_ = nullptr;
  uint32_t ch_ = 1;
  uint32_t newFill_ = 0;
  int histBlocks_ = 0;
  int64_t blockCaptureUs_ = 0;
  uint16_t pendingFlags_ = 0;
  uint32_t seq_ = 0;
  uint32_t streamId_ = 0;
  uint64_t frameCounter_ = 0;

  // device timeline tracking
  bool haveDevPos_ = false;
  uint64_t expectedDevPos_ = 0;
  std::atomic<int64_t> ppmBaseFrames_{-1}, ppmBaseQpc_{0}, ppmLastFrames_{0}, ppmLastQpc_{0};

  // test signal
  double tonePhase_ = 0;
  std::vector<float> click_;
  size_t clickPos_ = SIZE_MAX;
  uint64_t nextClick_ = 0;
  uint64_t clickInterval_ = 24000;

  // stats
  std::atomic<uint64_t> packetsBuilt_{0}, packetsSent_{0}, sendErrors_{0}, glitches_{0}, gapFrames_{0}, clipped_{0},
      frames_{0};
  std::atomic<uint64_t> discoverReplies_{0};
  std::atomic<uint32_t> peakBits_[kMaxChannels] = {};
  std::atomic<uint32_t> returnPeakBits_{0};
  WindowedHistogram captureAge_{0.0, 200.0};

  Client clients_[kMaxClients];
  std::mutex clientsMutex_;  // serialises add/remove (control thread vs. main thread)

  // measurement
  SpscRing<float> returnRing_{1u << 19};
  SpscRing<uint64_t> clickRing_{1024};
  std::mutex measureMutex_;
  std::vector<double> measured_;
  size_t misses_ = 0;
  double lastMs_ = 0, lastNcc_ = 0;
  FILE* csv_ = nullptr;

  std::thread control_, analyzer_;
  std::atomic<bool> stop_{false};
};

}  // namespace vmon
