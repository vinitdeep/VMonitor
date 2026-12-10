// V Monitor Android receiver engine (native).
//
// Threads:
//   network thread  - UDP receive (poll), Hello keep-alive/reconnect, clock sync, statistics
//   audio callback  - Oboe/AAudio low-latency exclusive output: jitter buffer playout,
//                     adaptive latency + drift control, concealment, gain, limiter
//   UI thread       - getStats() / setters via JNI
// The audio callback never locks, allocates or makes system calls.
#pragma once

#include <netinet/in.h>
#include <oboe/Oboe.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "clock_sync.h"
#include "jitter_buffer.h"
#include "latency_histogram.h"
#include "playout.h"
#include "vmon_protocol.h"

namespace vmon {

// Indices of the statistics array shared with Kotlin (Stats.kt mirrors these).
enum Stat : int {
  kStState = 0,
  kStPacketsRx,
  kStPacketsLost,
  kStPacketsLate,
  kStRecoveredFrames,
  kStUnderruns,
  kStConcealedFrames,
  kStXruns,
  kStJitterBufferMs,
  kStHeadroomMs,
  kStOutputLatencyMs,
  kStOutputBufferMs,
  kStBurstFrames,
  kStOutputRate,
  kStTxRate,
  kStTxChannels,
  kStFramesPerPacket,
  kStRttMs,
  kStNetP50,
  kStNetP95,
  kStNetP99,
  kStJitterMs,
  kStDriftPpm,
  kStMmap,
  kStExclusive,
  kStPeakL,
  kStPeakR,
  kStLimiterDb,
  kStAudioApi,
  kStRestarts,
  kStDeviceId,
  kStCaptureToArrivalP50,
  kStSignalLosses,
  kStLatencyMode,
  kStDuplicates,
  kStRatioPpm,
  kStSkips,
  kStRedundancy,
  kStCbFramesMax,     // largest callback (frames) since last read
  kStCbGapMaxMs,      // largest interval between callbacks since last read
  kStArrivalGapMaxMs, // largest gap between packet arrivals since last read
  kStCount
};

class Engine : public oboe::AudioStreamDataCallback, public oboe::AudioStreamErrorCallback {
 public:
  enum State { kStopped = 0, kConnecting = 1, kWaiting = 2, kPlaying = 3, kSignalLost = 4, kError = 5 };

  Engine();
  ~Engine() override;

  bool start(const std::string& host, int port, int localPort, const std::string& name);
  void stop();

  void setVolumeDb(float db);
  void setMuted(bool muted) { muted_.store(muted); }
  void setLatencyMode(int mode) { mode_.store(mode < 0 ? 0 : (mode > 2 ? 2 : mode)); }
  void setOutputRoute(int route) { route_.store(route); }
  void getStats(double* out, int n);
  std::string lastError();

  oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream, void* audioData, int32_t numFrames) override;
  void onErrorAfterClose(oboe::AudioStream* stream, oboe::Result error) override;

 private:
  bool openStream();
  void closeStream();
  void netMain();
  void handleAudio(const uint8_t* buf, size_t n, int64_t arrivalUs);
  void sendHello(int fd, const sockaddr_in& srv);
  void setError(const std::string& e);
  void clearGauges();

  // ---- shared ----
  JitterBuffer jb_;
  ClockSync sync_;
  std::atomic<bool> running_{false};
  std::atomic<int> state_{kStopped};
  std::atomic<float> volLin_{1.0f};
  std::atomic<bool> muted_{false};
  std::atomic<int> mode_{kBalanced};
  std::atomic<int> route_{0};

  // stream description published by the network thread
  std::atomic<uint32_t> streamGen_{0};
  std::atomic<uint32_t> txRate_{0};
  std::atomic<int> txChannels_{0};
  std::atomic<int> framesPerPacket_{0};
  std::atomic<int> redundancy_{0};
  std::atomic<int64_t> lastArrivalNs_{0};

  // ---- network thread ----
  std::thread net_;
  std::string host_, name_;
  int port_ = kDefaultServerPort, localPort_ = kDefaultClientPort;
  uint32_t clientId_ = 0;
  uint32_t curStreamId_ = 0;
  int64_t offset_ = 0;  // local frame index = remote + offset_
  bool haveSeq_ = false;
  uint32_t expectedSeq_ = 0;
  int64_t prevTransitUs_ = 0;
  bool havePrevTransit_ = false;
  double jitterUs_ = 0;
  int64_t lastAudioUs_ = 0, lastAckUs_ = 0;
  bool everPlayed_ = false;
  WindowedHistogram transit_{-20.0, 180.0};
  WindowedHistogram capToArrival_{-20.0, 180.0};
  std::atomic<double> netP50_{0}, netP95_{0}, netP99_{0}, capP50_{0}, jitterMs_{0};
  std::atomic<uint64_t> packetsRx_{0}, packetsLost_{0}, packetsLate_{0}, recovered_{0}, duplicates_{0};

  // ---- audio thread ----
  std::mutex streamMutex_;  // guards stream_/tuner_ against the UI thread and reopen (never taken in the callback)
  std::shared_ptr<oboe::AudioStream> stream_;
  std::unique_ptr<oboe::LatencyTuner> tuner_;
  std::atomic<int32_t> outRate_{48000};
  uint32_t seenGen_ = 0xFFFFFFFFu;
  Playout playout_;
  // Timing diagnostics, 2 s windows: *Cur_ is being collected, *Win_ is the last full window.
  int64_t lastCbNs_ = 0, cbWinStartNs_ = 0;
  int32_t cbFramesCur_ = 0;
  float cbGapCur_ = 0;
  std::atomic<int32_t> cbFramesWin_{0};
  std::atomic<float> cbGapWin_{0}, arrGapWin_{0};
  float arrGapCur_ = 0, kGapCur_ = 0;
  int64_t lastKernelUs_ = 0;
  int64_t arrWinStartUs_ = 0;
  std::atomic<uint64_t> restarts_{0};

  std::mutex errMutex_;
  std::string lastError_;
};

}  // namespace vmon
