// NTP-style estimate of (transmitter clock - receiver clock) from Hello/HelloAck exchanges.
//   t0 = receiver send, t1 = transmitter receive, t2 = transmitter send, t3 = receiver receive
//   offset = ((t1 - t0) + (t2 - t3)) / 2      rtt = (t3 - t0) - (t2 - t1)
// The sample with the smallest round trip in a short history is used, because queueing
// delay only ever adds to a round trip. Accuracy is limited by path asymmetry (at most
// rtt/2), so one-way delays derived from it are estimates and are labelled as such.
#pragma once

#include <atomic>
#include <cstdint>

namespace vmon {

class ClockSync {
 public:
  // Writer: one thread only.
  void add(int64_t t0, int64_t t1, int64_t t2, int64_t t3) {
    int64_t rtt = (t3 - t0) - (t2 - t1);
    if (rtt < 0) rtt = 0;
    const int64_t off = ((t1 - t0) + (t2 - t3)) / 2;
    hist_[n_ % kN] = {rtt, off};
    ++n_;
    const int count = n_ < kN ? n_ : kN;
    int best = 0;
    for (int i = 1; i < count; ++i)
      if (hist_[i].rtt < hist_[best].rtt) best = i;
    offsetUs_.store(hist_[best].offset, std::memory_order_relaxed);
    minRttUs_.store(hist_[best].rtt, std::memory_order_relaxed);
    lastRttUs_.store(rtt, std::memory_order_relaxed);
    valid_.store(true, std::memory_order_release);
  }
  void reset() {
    n_ = 0;
    valid_.store(false, std::memory_order_relaxed);
  }

  // Readers: any thread.
  bool valid() const { return valid_.load(std::memory_order_acquire); }
  int64_t offsetUs() const { return offsetUs_.load(std::memory_order_relaxed); }  // tx = rx + offset
  int64_t minRttUs() const { return minRttUs_.load(std::memory_order_relaxed); }
  int64_t lastRttUs() const { return lastRttUs_.load(std::memory_order_relaxed); }

 private:
  static constexpr int kN = 32;  // ~6 s of history at 5 Hz
  struct Sample {
    int64_t rtt, offset;
  };
  Sample hist_[kN] = {};
  int n_ = 0;
  std::atomic<int64_t> offsetUs_{0}, minRttUs_{0}, lastRttUs_{0};
  std::atomic<bool> valid_{false};
};

}  // namespace vmon
