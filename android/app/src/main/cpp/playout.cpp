#include "playout.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vmon {

namespace {

constexpr double kWindowSec = 0.5;

void atomicMaxF(std::atomic<float>& a, float v) {
  float cur = a.load(std::memory_order_relaxed);
  while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
  }
}

inline float hermite(float xm1, float x0, float x1, float x2, float t) {
  const float c1 = 0.5f * (x1 - xm1);
  const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
  const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
  return ((c3 * t + c2) * t + c1) * t + x0;
}

}  // namespace

const Playout::ModeParams& Playout::params(int mode) {
  static const ModeParams p[3] = {
      // safety  windows  k  initial  skip  slew
      {0.50, 6, 0, 3.0, 8.0, 0.005},     // Ultra-low: smallest buffer
      {1.00, 12, 0, 6.0, 12.0, 0.005},   // Balanced
      {4.00, 40, 0, 15.0, 30.0, 0.003},  // Stable: rides out Wi-Fi spikes
  };
  return p[mode < 0 ? 0 : (mode > 2 ? 2 : mode)];
}

void Playout::setOutputRate(int32_t rate) {
  outRate_ = rate > 0 ? rate : 48000;
  gainCoef_ = static_cast<float>(1.0 - std::exp(-1.0 / (0.005 * outRate_)));  // 5 ms gain ramps
  decay_ = static_cast<float>(std::exp(-1.0 / (0.002 * outRate_)));           // 2 ms concealment fade
  relCoef_ = static_cast<float>(std::exp(-1.0 / (0.100 * outRate_)));         // 100 ms limiter release
  play_ = false;
  if (txRate_ > 0) nominal_ = ratio_ = txRate_ / outRate_;
}

void Playout::resetStream(double txRate) {
  txRate_ = txRate;
  nominal_ = txRate_ > 0 ? txRate_ / outRate_ : 1.0;
  ratio_ = nominal_;
  driftEst_ = corr_ = 0;
  play_ = false;
  histCount_ = histPos_ = 0;
  outElapsed_ = lastNewest_ = 0;
  winAdvanced_ = false;
  winMaxD_ = -1e300;
  dCount_ = dPos_ = driftWin_ = 0;
}

bool Playout::interp(const JitterBuffer& jb, double pos, float& l, float& r) const {
  const double fl = std::floor(pos);
  const int64_t i = static_cast<int64_t>(fl);
  const float t = static_cast<float>(pos - fl);
  float l0, r0, l1, r1;
  if (!jb.get(i, l0, r0) || !jb.get(i + 1, l1, r1)) return false;
  float lm, rm, l2, r2;
  if (jb.get(i - 1, lm, rm) && jb.get(i + 2, l2, r2)) {
    l = hermite(lm, l0, l1, l2, t);
    r = hermite(rm, r0, r1, r2, t);
  } else {
    l = l0 + (l1 - l0) * t;
    r = r0 + (r1 - r0) * t;
  }
  return true;
}

void Playout::render(const JitterBuffer& jb, bool flowing, int mode, float targetGain, float* out, int n, int outCh) {
  const int64_t newest = jb.newestEnd();
  const ModeParams& mp = params(mode);

  // Drift estimator input (independent of playback state).
  if (newest != lastNewest_) {
    winAdvanced_ = true;
    lastNewest_ = newest;
  }
  const double d = static_cast<double>(newest) - nominal_ * static_cast<double>(outElapsed_);
  if (newest > 0 && d > winMaxD_) winMaxD_ = d;
  outElapsed_ += n;
  if (++driftWin_ * n >= kWindowSec * outRate_) updateDrift();

  float l0, r0;
  if (!play_) {
    const double start = static_cast<double>(newest) - mp.initialMs * txRate_ / 1000.0;
    // Start only when the first frame to play has arrived (avoids "concealing" frames that
    // were never sent) and audio is flowing.
    if (flowing && txRate_ > 0 && newest > 0 && jb.get(static_cast<int64_t>(std::floor(start)), l0, r0)) {
      readPos_ = start;
      play_ = true;
      curGain_ = 0.0f;  // fade in
      missRun_ = 0;
      holdL_ = holdR_ = 0;
      xfade_ = recover_ = 0;
      winMin_ = 1e30;
      winFillSum_ = stallWin_ = 0;
      winFillN_ = winFrames_ = 0;
    } else {
      std::memset(out, 0, sizeof(float) * static_cast<size_t>(n) * outCh);
      readFloor_.store(-1, std::memory_order_release);
      return;
    }
  }

  // Headroom: frames available beyond what this callback consumes.
  const double headroom = static_cast<double>(newest) - readPos_ - (n * ratio_ + 3.0);
  if (headroom < winMin_) winMin_ = headroom;
  winFillSum_ += static_cast<double>(newest) - readPos_;
  ++winFillN_;

  uint64_t nConcealed = 0, nUnderruns = 0;
  float pkL = 0, pkR = 0, minG = 1.0f;

  for (int i = 0; i < n; ++i) {
    float l, r;
    if (interp(jb, readPos_, l, r)) {
      if (xfade_ > 0) {  // crossfade after a forward jump
        float ol, orr;
        if (interp(jb, oldPos_, ol, orr)) {
          const float a = static_cast<float>(xfade_) / kXfade;
          l = a * ol + (1 - a) * l;
          r = a * orr + (1 - a) * r;
        }
        oldPos_ += ratio_;
        --xfade_;
      }
      if (missRun_ > 0) {
        recover_ = kRecover;
        missRun_ = 0;
      }
      if (recover_ > 0) {  // smooth return from concealment
        const float a = static_cast<float>(recover_) / kRecover;
        l = a * holdL_ + (1 - a) * l;
        r = a * holdR_ + (1 - a) * r;
        --recover_;
      }
      holdL_ = l;
      holdR_ = r;
      readPos_ += ratio_;
    } else {
      const int64_t i0 = static_cast<int64_t>(std::floor(readPos_));
      if (newest > i0 + 1) {
        // Newer audio exists, so these frames were lost: conceal and keep time.
        ++nConcealed;
        readPos_ += ratio_;
      } else {
        // Buffer ran dry: stall the playhead (adds latency) instead of skipping audio.
        if (missRun_ == 0) ++nUnderruns;
        stallWin_ += ratio_;
      }
      ++missRun_;
      recover_ = 0;
      holdL_ *= decay_;
      holdR_ *= decay_;
      l = holdL_;
      r = holdR_;
    }

    curGain_ += (targetGain - curGain_) * gainCoef_;
    l *= curGain_;
    r *= curGain_;
    // Peak limiter: instant attack (no look-ahead, so no added latency), 100 ms release.
    const float pk = std::max(std::fabs(l), std::fabs(r));
    env_ = pk > env_ ? pk : env_ * relCoef_;
    if (env_ > kCeiling) {
      const float g = kCeiling / env_;
      l *= g;
      r *= g;
      if (g < minG) minG = g;
    }
    l = std::clamp(l, -kCeiling, kCeiling);
    r = std::clamp(r, -kCeiling, kCeiling);
    pkL = std::max(pkL, std::fabs(l));
    pkR = std::max(pkR, std::fabs(r));
    if (outCh == 2) {
      out[2 * i] = l;
      out[2 * i + 1] = r;
    } else {
      for (int c = 0; c < outCh; ++c) out[i * outCh + c] = c == 0 ? 0.5f * (l + r) : 0.0f;
    }
  }

  if (missRun_ > 0 && !flowing) {
    // Connection lost: concealment has already faded to silence. Resync when audio returns.
    play_ = false;
    signalLosses.fetch_add(1, std::memory_order_relaxed);
  }
  readFloor_.store(play_ ? static_cast<int64_t>(std::floor(readPos_)) - 2 : -1, std::memory_order_release);
  if (nConcealed) concealed.fetch_add(nConcealed, std::memory_order_relaxed);
  if (nUnderruns) underruns.fetch_add(nUnderruns, std::memory_order_relaxed);
  atomicMaxF(peakL, pkL);
  atomicMaxF(peakR, pkR);
  if (minG < 1.0f) atomicMaxF(limiterDb, -20.0f * std::log10(minG));

  winFrames_ += n;
  if (play_ && winFrames_ >= kWindowSec * outRate_) runController(mode);
}

void Playout::updateDrift() {
  // Called once per ~0.5 s of output, whether playing or not.
  if (winAdvanced_ && winMaxD_ > -1e299) {
    dX_[dPos_] = static_cast<double>(outElapsed_);
    dY_[dPos_] = winMaxD_;
    dPos_ = (dPos_ + 1) % kDrift;
    if (dCount_ < kDrift) ++dCount_;
  }
  winAdvanced_ = false;
  winMaxD_ = -1e300;
  driftWin_ = 0;
  if (dCount_ < 8) return;  // need ~4 s before trusting a slope
  double mx = 0, my = 0;
  for (int i = 0; i < dCount_; ++i) {
    mx += dX_[i];
    my += dY_[i];
  }
  mx /= dCount_;
  my /= dCount_;
  double sxx = 0, sxy = 0;
  for (int i = 0; i < dCount_; ++i) {
    sxx += (dX_[i] - mx) * (dX_[i] - mx);
    sxy += (dX_[i] - mx) * (dY_[i] - my);
  }
  if (sxx <= 0) return;
  const double est = std::clamp(sxy / sxx / nominal_, -0.002, 0.002);  // relative rate error
  driftEst_ += 0.3 * (est - driftEst_);
  driftPpm.store(static_cast<float>(driftEst_ * 1e6), std::memory_order_relaxed);
}

void Playout::runController(int mode) {
  const ModeParams& mp = params(mode);
  const double windowOut = static_cast<double>(winFrames_);
  // Stalls in this window raised the playhead lag for everything measured before them.
  for (int i = 0; i < kHist; ++i) hist_[i] += stallWin_;
  hist_[histPos_] = winMin_ + stallWin_;
  histPos_ = (histPos_ + 1) % kHist;
  if (histCount_ < kHist) ++histCount_;

  const int m = std::min(histCount_, mp.windows);
  double v[kHist];
  for (int i = 0; i < m; ++i) v[i] = hist_[(histPos_ - 1 - i + kHist) % kHist];
  const int k = std::min(mp.k, m - 1);
  std::nth_element(v, v + k, v + m);
  const double robust = v[k];
  const double fs = txRate_ / 1000.0;  // frames per ms
  const double excess = robust - mp.safetyMs * fs;

  double shift = 0;  // predicted change of future headroom (frames)
  if (histCount_ >= 2 && excess > mp.skipMs * fs) {
    const double jump = excess * 0.8;
    oldPos_ = readPos_;
    readPos_ += jump;
    xfade_ = kXfade;
    corr_ = 0;
    shift = -jump;
    skips.fetch_add(1, std::memory_order_relaxed);
  } else {
    double c = 0;
    if (excess < 0)
      c = excess / windowOut;  // add latency quickly
    else if (histCount_ >= 4)
      c = 0.5 * excess / windowOut;  // remove it gently
    const double lim = mp.maxSlew * nominal_;
    corr_ = std::clamp(c, -lim, lim);
    shift = -corr_ * windowOut;
  }
  for (int i = 0; i < kHist; ++i) hist_[i] += shift;
  ratio_ = nominal_ * (1.0 + driftEst_) + corr_;

  jitterBufferMs.store(static_cast<float>(winFillN_ ? winFillSum_ / winFillN_ / fs : 0), std::memory_order_relaxed);
  headroomMs.store(static_cast<float>(robust / fs), std::memory_order_relaxed);
  ratioPpm.store(static_cast<float>((ratio_ / nominal_ - 1.0) * 1e6), std::memory_order_relaxed);
  winMin_ = 1e30;
  winFillSum_ = stallWin_ = 0;
  winFillN_ = winFrames_ = 0;
}

}  // namespace vmon
