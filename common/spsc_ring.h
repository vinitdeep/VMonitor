// Single-producer / single-consumer lock-free ring buffer.
// All memory is allocated in the constructor; write()/read() never allocate, lock or block,
// so they are safe to call from a real-time audio thread.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <vector>

namespace vmon {

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // structure padded due to alignas
#endif

template <typename T>
class SpscRing {
 public:
  explicit SpscRing(size_t minCapacity = 1024) {
    size_t c = 1;
    while (c < minCapacity) c <<= 1;
    buf_.resize(c);
    mask_ = c - 1;
  }

  size_t capacity() const { return buf_.size(); }

  // Producer side.
  size_t writeAvailable() const {
    return buf_.size() - (head_.load(std::memory_order_relaxed) - tail_.load(std::memory_order_acquire));
  }
  size_t write(const T* src, size_t n) {
    const size_t head = head_.load(std::memory_order_relaxed);
    const size_t tail = tail_.load(std::memory_order_acquire);
    n = std::min(n, buf_.size() - (head - tail));
    const size_t idx = head & mask_;
    const size_t first = std::min(n, buf_.size() - idx);
    std::copy(src, src + first, buf_.data() + idx);
    std::copy(src + first, src + n, buf_.data());
    head_.store(head + n, std::memory_order_release);
    return n;
  }
  bool push(const T& v) { return write(&v, 1) == 1; }

  // Consumer side.
  size_t readAvailable() const {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_relaxed);
  }
  size_t read(T* dst, size_t n) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    const size_t head = head_.load(std::memory_order_acquire);
    n = std::min(n, head - tail);
    const size_t idx = tail & mask_;
    const size_t first = std::min(n, buf_.size() - idx);
    std::copy(buf_.data() + idx, buf_.data() + idx + first, dst);
    std::copy(buf_.data(), buf_.data() + (n - first), dst + first);
    tail_.store(tail + n, std::memory_order_release);
    return n;
  }
  bool pop(T& v) { return read(&v, 1) == 1; }

 private:
  std::vector<T> buf_;
  size_t mask_ = 0;
  alignas(64) std::atomic<size_t> head_{0};
  alignas(64) std::atomic<size_t> tail_{0};
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

}  // namespace vmon
