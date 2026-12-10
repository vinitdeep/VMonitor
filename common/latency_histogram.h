// Fixed-bin histogram for latency values in milliseconds.
// add() is wait-free and allocation-free (relaxed atomics), so real-time audio and
// network threads may record into it while a UI thread reads percentiles.
#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>

namespace vmon {

struct Percentiles {
  uint64_t count = 0;
  double min = 0, median = 0, p95 = 0, p99 = 0, max = 0, mean = 0;
};

class LatencyHistogram {
 public:
  static constexpr int kBins = 4000;

  explicit LatencyHistogram(double minMs = -20.0, double maxMs = 180.0) { configure(minMs, maxMs); }

  // Not thread-safe: call before any add().
  void configure(double minMs, double maxMs) {
    min_ = minMs;
    width_ = (maxMs - minMs) / kBins;
    reset();
  }

  void add(double ms) {
    int b = static_cast<int>((ms - min_) / width_);
    if (b < 0) b = 0;
    if (b >= kBins) b = kBins - 1;
    bins_[b].fetch_add(1, std::memory_order_relaxed);
    count_.fetch_add(1, std::memory_order_relaxed);
    const int64_t us = static_cast<int64_t>(std::llround(ms * 1000.0));
    sumUs_.fetch_add(us, std::memory_order_relaxed);
    int64_t cur = minUs_.load(std::memory_order_relaxed);
    while (us < cur && !minUs_.compare_exchange_weak(cur, us, std::memory_order_relaxed)) {
    }
    cur = maxUs_.load(std::memory_order_relaxed);
    while (us > cur && !maxUs_.compare_exchange_weak(cur, us, std::memory_order_relaxed)) {
    }
  }

  void reset() {
    for (auto& b : bins_) b.store(0, std::memory_order_relaxed);
    count_.store(0, std::memory_order_relaxed);
    sumUs_.store(0, std::memory_order_relaxed);
    minUs_.store(INT64_MAX, std::memory_order_relaxed);
    maxUs_.store(INT64_MIN, std::memory_order_relaxed);
  }

  Percentiles compute() const {
    Percentiles p;
    uint64_t total = 0;
    for (const auto& b : bins_) total += b.load(std::memory_order_relaxed);
    if (total == 0) return p;
    p.count = total;
    p.min = minUs_.load(std::memory_order_relaxed) / 1000.0;
    p.max = maxUs_.load(std::memory_order_relaxed) / 1000.0;
    const uint64_t n = count_.load(std::memory_order_relaxed);
    p.mean = n ? (sumUs_.load(std::memory_order_relaxed) / 1000.0) / static_cast<double>(n) : 0.0;
    const double targets[3] = {0.5, 0.95, 0.99};
    double* outs[3] = {&p.median, &p.p95, &p.p99};
    uint64_t cum = 0;
    int t = 0;
    for (int i = 0; i < kBins && t < 3; ++i) {
      cum += bins_[i].load(std::memory_order_relaxed);
      while (t < 3 && static_cast<double>(cum) >= targets[t] * static_cast<double>(total)) {
        *outs[t] = min_ + (i + 0.5) * width_;
        ++t;
      }
    }
    // Bin centres can sit just outside the observed range; clamp for display.
    for (double* o : outs) {
      if (*o < p.min) *o = p.min;
      if (*o > p.max) *o = p.max;
    }
    return p;
  }

 private:
  double min_ = 0, width_ = 1;
  std::atomic<uint32_t> bins_[kBins];
  std::atomic<uint64_t> count_{0};
  std::atomic<int64_t> sumUs_{0}, minUs_{0}, maxUs_{0};
};

// A since-start histogram plus a rolling window that the reader rotates periodically.
// Rotation races with add() for at most one sample, which is acceptable for statistics.
class WindowedHistogram {
 public:
  explicit WindowedHistogram(double minMs = -20.0, double maxMs = 180.0) {
    total_.configure(minMs, maxMs);
    win_[0].configure(minMs, maxMs);
    win_[1].configure(minMs, maxMs);
  }

  void add(double ms) {
    total_.add(ms);
    win_[active_.load(std::memory_order_relaxed)].add(ms);
  }
  // Returns the statistics of the window that just closed and starts a new one.
  Percentiles rotate() {
    const int old = active_.load(std::memory_order_relaxed);
    win_[1 - old].reset();
    active_.store(1 - old, std::memory_order_relaxed);
    return win_[old].compute();
  }
  Percentiles total() const { return total_.compute(); }
  void reset() {
    total_.reset();
    win_[0].reset();
    win_[1].reset();
  }

 private:
  LatencyHistogram total_;
  LatencyHistogram win_[2];
  std::atomic<int> active_{0};
};

}  // namespace vmon
