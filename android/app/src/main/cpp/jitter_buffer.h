// Sample-indexed, lock-free jitter buffer.
//
// Every frame is stored at slot (frameIndex mod capacity) together with a stamp holding its
// frame index. The reader asks for a specific frame index and gets it only if the stamp
// matches, so reordering, duplicates (redundant copies) and gaps need no bookkeeping:
//   writer (network thread): store samples, then publish the stamp (release)
//   reader (audio callback):  load the stamp (acquire), then read the samples
// The writer refuses frames that would overwrite slots the reader may still need.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

namespace vmon {

class JitterBuffer {
 public:
  static constexpr int64_t kCapacity = 1 << 14;  // frames (341 ms at 48 kHz)
  static constexpr int64_t kMask = kCapacity - 1;

  JitterBuffer()
      : left_(new float[kCapacity]), right_(new float[kCapacity]), stamps_(new std::atomic<int64_t>[kCapacity]) {
    for (int64_t i = 0; i < kCapacity; ++i) {
      left_[i] = right_[i] = 0.0f;
      stamps_[i].store(-1, std::memory_order_relaxed);
    }
  }

  struct WriteResult {
    int stored = 0;      // frames newly stored
    int duplicate = 0;   // already present (redundant copy of a frame we have)
    int late = 0;        // behind the playhead: arrived too late to be played
    int overflow = 0;    // too far ahead of the playhead
    int storedBefore = 0;  // newly stored frames that precede `newStart` (recovered by redundancy)
  };

  // Writer thread only. `readFloor` is the oldest frame the reader may still read.
  WriteResult write(int64_t first, const int16_t* pcm, int frames, int channels, int64_t readFloor, int64_t newStart) {
    WriteResult r;
    for (int i = 0; i < frames; ++i) {
      const int64_t idx = first + i;
      if (idx < readFloor) {
        ++r.late;
        continue;
      }
      if (idx >= readFloor + kCapacity - 256) {
        ++r.overflow;
        continue;
      }
      const int64_t slot = idx & kMask;
      if (stamps_[slot].load(std::memory_order_relaxed) == idx) {
        ++r.duplicate;
        continue;
      }
      const int16_t* s = pcm + static_cast<size_t>(i) * channels;
      const float l = s[0] * (1.0f / 32768.0f);
      left_[slot] = l;
      right_[slot] = channels > 1 ? s[1] * (1.0f / 32768.0f) : l;
      stamps_[slot].store(idx, std::memory_order_release);
      ++r.stored;
      if (idx < newStart) ++r.storedBefore;
    }
    const int64_t end = first + frames;
    if (end > newestEnd_.load(std::memory_order_relaxed)) newestEnd_.store(end, std::memory_order_release);
    return r;
  }

  // Reader thread.
  inline bool get(int64_t idx, float& l, float& r) const {
    const int64_t slot = idx & kMask;
    if (stamps_[slot].load(std::memory_order_acquire) != idx) return false;
    l = left_[slot];
    r = right_[slot];
    return true;
  }

  // One past the highest frame index written so far (may include gaps).
  int64_t newestEnd() const { return newestEnd_.load(std::memory_order_acquire); }

 private:
  std::unique_ptr<float[]> left_, right_;
  std::unique_ptr<std::atomic<int64_t>[]> stamps_;
  std::atomic<int64_t> newestEnd_{0};
};

}  // namespace vmon
