// Playout: everything the audio callback does, independent of Oboe/Android so it can be
// unit-tested and simulated on a PC (tests/playout_sim.cpp).
//
//   jitter buffer -> fractional read (cubic Hermite) at `ratio` -> concealment -> gain -> limiter
//
// Two independent loops run once per 0.5 s window:
//  1. Clock drift (transmitter ADC vs phone DAC): least-squares slope of the per-window
//     maximum of (newest frame received - nominal * output frames played). The maximum picks
//     the least-delayed packet of each window, so network jitter and stalls do not bias it.
//     The estimate is fed forward into the playback rate.
//  2. Latency: the minimum headroom (audio available beyond what a callback needs) of each
//     window is tracked; the playout keeps `safety` ms above the k-th smallest of the last N
//     window minima, by playing up to maxSlew fast/slow, or by jumping forward with a
//     crossfade when far too much is buffered. A real underrun stalls the playhead, which
//     raises the latency by exactly the stall length.
#pragma once

#include <atomic>
#include <cstdint>

#include "jitter_buffer.h"

namespace vmon {

enum LatencyMode { kUltraLow = 0, kBalanced = 1, kStable = 2 };

class Playout {
 public:
  struct ModeParams {
    double safetyMs;   // headroom kept above the worst recent window
    int windows;       // history length (0.5 s windows)
    int k;             // use the k-th smallest window minimum (0 = minimum)
    double initialMs;  // buffer at (re)start
    double skipMs;     // excess above which we jump forward instead of resampling
    double maxSlew;    // max playback-rate deviation used to adjust latency
  };
  static const ModeParams& params(int mode);

  // Not real-time: call before rendering starts (or from the callback thread itself).
  void setOutputRate(int32_t rate);
  // Audio thread: the transmitter stream (rate) changed; restart playout.
  void resetStream(double txRate);

  // Audio thread. Real-time safe: no locks, allocation or system calls.
  // `flowing` = packets arrived recently; `targetGain` = linear volume (0 when muted).
  void render(const JitterBuffer& jb, bool flowing, int mode, float targetGain, float* out, int n, int outCh);

  // Oldest frame index the playout may still read (-1 when not playing). Any thread.
  int64_t readFloor() const { return readFloor_.load(std::memory_order_acquire); }
  bool playing() const { return play_; }
  bool starving() const { return missRun_ > 0; }
  double readPosition() const { return readPos_; }  // audio thread / tests only

  // Statistics (any thread).
  std::atomic<uint64_t> underruns{0}, concealed{0}, signalLosses{0}, skips{0};
  std::atomic<float> jitterBufferMs{0}, headroomMs{0}, driftPpm{0}, ratioPpm{0}, peakL{0}, peakR{0}, limiterDb{0};

 private:
  bool interp(const JitterBuffer& jb, double pos, float& l, float& r) const;
  void runController(int mode);
  void updateDrift();

  static constexpr float kCeiling = 0.891f;  // -1 dBFS
  static constexpr int kXfade = 96;
  static constexpr int kRecover = 32;
  static constexpr int kHist = 64;

  int32_t outRate_ = 48000;
  double txRate_ = 0;
  double nominal_ = 1.0, ratio_ = 1.0, driftEst_ = 0.0, corr_ = 0.0;
  bool play_ = false;
  double readPos_ = 0, oldPos_ = 0;
  int xfade_ = 0, recover_ = 0;
  int64_t missRun_ = 0;
  float holdL_ = 0, holdR_ = 0;
  float curGain_ = 0, env_ = 0;
  float gainCoef_ = 0.004f, decay_ = 0.99f, relCoef_ = 0.9998f;
  double hist_[kHist] = {};
  int histCount_ = 0, histPos_ = 0;
  double winMin_ = 1e30, winFillSum_ = 0, stallWin_ = 0;
  int64_t winFillN_ = 0, winFrames_ = 0;
  // drift estimator
  static constexpr int kDrift = 64;  // 32 s of windows
  int64_t outElapsed_ = 0;           // output frames since the stream started
  int64_t lastNewest_ = 0;
  bool winAdvanced_ = false;
  double winMaxD_ = -1e300;
  double dX_[kDrift] = {}, dY_[kDrift] = {};
  int dCount_ = 0, dPos_ = 0, driftWin_ = 0;
  std::atomic<int64_t> readFloor_{-1};
};

}  // namespace vmon
